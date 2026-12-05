#include "exec/exec_service.h"
#include <mutex>

#include "core/utf8_text.h"
#include "exec_session_internal.h"

#include "mux/mux_ownership.h"
#include <algorithm>
#include <cstdint>
#include <exception>
#include <future>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/exception_message.h"
#include "core/logging.h"
#include "core/text_utils.h"
#include "exec/exec_types.h"
#include "exec/process_session.h"
#include "platform/platform.h"
#include "policy/filesystem_sandbox.h"
#include "rpc/error_context.h"
#include "rpc/exec_request_utils.h"
#include "rpc/rpc_failures.h"

namespace {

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

void run_on_loop(EventLoop* loop, std::function<void()> action) {
    if (loop)
        loop->post(std::move(action));
    else
        action();
}

void deliver_exec_callback(EventLoop* loop, const ExecCallback& callback, ExecRpcOutcome outcome) {
    if (!callback)
        return;
    run_on_loop(loop, [callback, outcome]() { callback(outcome); });
}

ExecRpcOutcome error_outcome(remote_exec::contract::RpcErrorCode code, const std::string& message) {
    ExecRpcOutcome outcome;
    outcome.has_error = true;
    outcome.error.code = code;
    outcome.error.message = message;
    return outcome;
}

} // namespace

namespace exec_service_detail {

ExecRpcOutcome catalog_error(remote_exec::contract::RpcErrorCode code, const std::string& message) {
    return error_outcome(code, message);
}

ExecRpcOutcome request_availability(const std::shared_ptr<MuxConnectionLease>& lease) {
    const auto availability =
        lease ? lease->availability() : MuxConnectionLease::Availability::Disconnected;
    if (availability == MuxConnectionLease::Availability::OwnerExpired)
        return catalog_error(
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "broker resource owner has expired"
        );
    if (availability == MuxConnectionLease::Availability::Disconnected)
        return catalog_error(
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
            "broker connection was replaced or disconnected"
        );
    return ExecRpcOutcome();
}

ExecRpcOutcome outcome_from_exception(const char* route, const std::exception_ptr& error) {
    try {
        if (error) {
            std::rethrow_exception(error);
        }
    } catch (const SessionLimitError& ex) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "exec_service",
            std::string(route) + " rejected: " + exception_message(std::current_exception())
        );
        ExecRpcOutcome outcome = catalog_error(
            remote_exec::contract::RpcErrorCode::ExecSessionLimitExceeded,
            exception_message(std::current_exception())
        );
        outcome.error.quota.has = true;
        outcome.error.quota.value.scope = "daemon";
        outcome.error.quota.value.resource = "sessions";
        return outcome;
    } catch (const path_encoding::Error& ex) {
        auto outcome = catalog_error(remote_exec::contract::RpcErrorCode::BadRequest, ex.what());
        outcome.error.details.set(
            "reason",
            remote_exec::id_tlv::ExtensionValue::string("filename_encoding")
        );
        return outcome;
    } catch (const SandboxError& ex) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "exec_service",
            std::string(route) + " denied: " + exception_message(std::current_exception())
        );
        return catalog_error(
            remote_exec::contract::RpcErrorCode::SandboxDenied,
            exception_message(std::current_exception())
        );
    } catch (const UnknownSessionError& ex) {
        return catalog_error(
            remote_exec::contract::RpcErrorCode::UnknownSession,
            exception_message(std::current_exception())
        );
    } catch (const StdinClosedError& ex) {
        return catalog_error(
            remote_exec::contract::RpcErrorCode::StdinClosed,
            exception_message(std::current_exception())
        );
    } catch (const StdinWriteTimeoutError& ex) {
        return catalog_error(
            remote_exec::contract::RpcErrorCode::StdinWriteTimeout,
            exception_message(std::current_exception())
        );
    } catch (const ProcessPtyResizeUnsupportedError& ex) {
        return catalog_error(
            remote_exec::contract::RpcErrorCode::TtyUnsupported,
            exception_message(std::current_exception())
        );
    } catch (const ExecRequestFailure& ex) {
        ExecRpcOutcome outcome =
            error_outcome(ex.code, exception_message(std::current_exception()));
        if (!ex.reason.empty())
            outcome.error.details.set(
                "reason",
                remote_exec::id_tlv::ExtensionValue::string(ex.reason)
            );
        if (!ex.workdir.empty())
            outcome.error.details.set(
                "workdir",
                remote_exec::id_tlv::ExtensionValue::string(utf8_text::diagnostic(ex.workdir))
            );
        attach_errno(outcome.error, ex.native_code);
        return outcome;
    } catch (...) {
        const auto message = exception_message(std::current_exception());
        REMOTE_EXEC_CPP_LOG(LOG_ERROR, "exec_service", std::string(route) + " failed: " + message);
        return catalog_error(remote_exec::contract::RpcErrorCode::Internal, message);
    }
    return catalog_error(remote_exec::contract::RpcErrorCode::Internal, "exec request failed");
}

} // namespace exec_service_detail

using exec_service_detail::catalog_error;
using exec_service_detail::outcome_from_exception;
using exec_service_detail::request_availability;

struct ExecStartWork {
    remote_exec::wire::ExecOpen request;
    std::shared_ptr<MuxConnectionLease> lease;
    std::shared_ptr<ExecStartRequestSpec> prepared;
    ExecCallback done;
    std::function<void(const std::string&)> published;
    EventLoop* request_loop = nullptr;
    std::shared_ptr<ExecRequestInterest> interest;
    EventLoop* owner_loop = nullptr;
    bool running = false;
    bool slot_reserved = false;
    std::weak_ptr<ExecSession> victim;
};

void deliver_start_result(
    const std::shared_ptr<ExecStartWork>& work,
    const ExecRpcOutcome& outcome
) {
    const auto done = work->done;
    if (work->request_loop)
        work->request_loop->post([done, outcome]() { done(outcome); });
    else if (done)
        done(outcome);
}
struct ExecAdmissionAction {
    enum class Kind { Launch, Complete, Evict };
    Kind kind = Kind::Launch;
    std::shared_ptr<ExecStartWork> start;
    std::shared_ptr<ExecSession> session;
    ExecRpcOutcome outcome;
};
struct ExecCloseRequest {
    remote_exec::wire::ExecCloseCause cause;
    EventLoop::Timer interrupt_grace;
};
struct ExecFinalizeWork {
    remote_exec::wire::SourceTerminal terminal;
};
struct ExecRetirementWork {
    enum class Policy : std::uint8_t { Committed, Abandon };
    Policy policy = Policy::Committed;
    enum class Phase : std::uint8_t { Waiting, Deleting };
    Phase phase = Phase::Waiting;
    std::vector<ExecCallback> done;
    std::vector<std::weak_ptr<ExecCallback>> waiters;
};

struct ExecExitNotification {
    std::mutex mutex;
    std::function<void(const ProcessExitResult&)> post;
};

void ExecService::record_capture_failure(
    const std::shared_ptr<ExecSession>& session,
    remote_exec::contract::ExecFailurePhase phase,
    const std::string& message,
    int native_code
) {
    using remote_exec::contract::ExecFailurePhase;
    const char* operation = phase == ExecFailurePhase::ProcessWait ? "exec_wait" : "exec_capture";
    if (session->capture_failure) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "exec_service",
            "session=" + session->id + " secondary " + operation + ": " + message
        );
        return;
    }
    auto error =
        to_wire_error(catalog_error(remote_exec::contract::RpcErrorCode::Internal, message).error);
    error.operation.has = true;
    error.operation.value = operation;
    error.details.set("phase", remote_exec::id_tlv::ExtensionValue::string(wire_value(phase)));
    attach_errno(error, native_code);
    session->capture_failure =
        std::make_shared<const remote_exec::wire::ErrorReply>(std::move(error));
    REMOTE_EXEC_CPP_LOG(
        LOG_ERROR,
        "exec_service",
        "session=" + session->id + " " + operation + ": " + message
    );
}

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
            } catch (...) {
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "exec_cleanup",
                    "uninstalled process: " + exception_message(std::current_exception())
                );
            }
            session->process->close_io();
        }
        if (session->output) {
            session->output->stop_io();
            std::string failure;
            if (!session->output->discard_files(&failure))
                REMOTE_EXEC_CPP_LOG(LOG_WARN, "exec_cleanup", failure);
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
    EventLoop* default_session_loop,
    BlockingPool* pool,
    const ExecReplayConfig& replay,
    const std::string& replay_id,
    unsigned long max_owner_sessions,
    std::vector<EventLoop*> session_loops
)
    : request_(request), target_(target), daemon_instance_id_(instance),
      stdin_write_timeout_ms_(stdin_timeout), max_open_sessions_(max_sessions),
      allow_exec_(enabled), session_loops_(std::move(session_loops)), next_session_loop_(0U),
      pool_(pool), replay_root_(replay, replay_id),
      owner_capacity_(max_owner_sessions ? max_owner_sessions : max_sessions), cancelled_(false) {
    if (session_loops_.empty())
        session_loops_.push_back(default_session_loop);
    for (const auto owner_loop : session_loops_)
        if (owner_loop == nullptr)
            throw std::invalid_argument("exec session loop cannot be null");
}
ExecService::~ExecService() {
    cancel_all();
}
std::shared_ptr<ExecSession> ExecService::find_session(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = sessions_.find(id);
    return it == sessions_.end() ? std::shared_ptr<ExecSession>() : it->second;
}
std::shared_ptr<ExecReplayLog> ExecService::find_output(const std::string& id) const {
    const auto session = find_session(id);
    return session ? session->output : std::shared_ptr<ExecReplayLog>();
}
std::shared_ptr<ExecSession> ExecService::authorized_session(
    const std::string& id,
    const std::shared_ptr<MuxConnectionLease>& lease,
    RpcFailure* error
) const {
    const auto available = request_availability(lease);
    if (available.has_error) {
        *error = available.error;
        return {};
    }
    auto session = find_session(id);
    if (!session) {
        *error = catalog_error(
                     remote_exec::contract::RpcErrorCode::UnknownSession,
                     "Unknown daemon session"
        )
                     .error;
        return {};
    }
    if (session->owner != lease->owner) {
        *error = catalog_error(
                     remote_exec::contract::RpcErrorCode::Unauthorized,
                     "session belongs to another broker"
        )
                     .error;
        return {};
    }
    return session;
}
std::shared_ptr<ExecReplayLog> ExecService::authorized_output(
    const std::string& id,
    const std::shared_ptr<MuxConnectionLease>& lease,
    RpcFailure* error
) const {
    const auto session = authorized_session(id, lease, error);
    if (!session)
        return {};
    if (session->output->discarded()) {
        *error = catalog_error(
                     remote_exec::contract::RpcErrorCode::UnknownSession,
                     "Unknown daemon session"
        )
                     .error;
        return {};
    }
    return session->output;
}
bool ExecService::adopt_session(
    const std::string& id,
    const std::shared_ptr<MuxConnectionLease>& lease
) {
    if (request_availability(lease).has_error)
        return false;
    const auto session = find_session(id);
    if (!session)
        return false;
    std::lock_guard<std::mutex> lock(session->handoff_mutex);
    if (session->owner != lease->owner || session->output->discarded() || !session->creation
        || session->creation->cancelled.load() || !lease->available())
        return false;
    session->creation.reset();
    session->provisional_state.store(false);
    return true;
}
EventLoop* ExecService::select_session_loop() {
    const auto selected = session_loops_[next_session_loop_];
    next_session_loop_ = (next_session_loop_ + 1U) % session_loops_.size();
    return selected;
}
std::shared_ptr<ExecRequestInterest> ExecService::start_async(
    remote_exec::wire::ExecOpen request,
    const std::shared_ptr<MuxConnectionLease>& lease,
    const ExecCallback& done,
    EventLoop* request_loop,
    const std::function<void(const std::string&)>& published
) {
    const auto work = std::make_shared<ExecStartWork>();
    work->request = std::move(request);
    work->lease = lease;
    work->done = done;
    work->published = published;
    work->request_loop = request_loop ? request_loop : session_loops_.front();
    work->interest = std::make_shared<ExecRequestInterest>();
    const auto admission_loop = work->request_loop;
    work->interest->wake = [this, admission_loop]() {
        admission_loop->post([this]() { admit_starts(); });
    };
    const auto available = request_availability(lease);
    if (available.has_error) {
        deliver_start_result(work, available);
        return work->interest;
    }
    if (!allow_exec_) {
        deliver_start_result(work, disabled_response());
        return work->interest;
    }
    bool queue_full = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_full = starts_.size() >= CONTROL_QUEUE_LIMIT || cancelled_.load();
        if (!queue_full)
            starts_.push_back(work);
    }
    if (queue_full) {
        deliver_start_result(
            work,
            cancelled_.load() ? catalog_error(
                                    remote_exec::contract::RpcErrorCode::DaemonUnavailable,
                                    "exec service is shutting down"
                                )
                              : busy_response()
        );
        return work->interest;
    }
    // Keep admission behind the current request-loop dispatch. Besides
    // preserving stream/lease ordering, this ensures a batch of requests
    // observed in one callback is fenced before any process can start.
    admission_loop->post([this]() { admit_starts(); });
    return work->interest;
}
#ifdef REMOTE_EXEC_CPP_TESTING
bool ExecService::process_exited_for_testing(const std::string& id) const {
    const auto session = find_session(id);
    return session && session->process_exited.load();
}
EventLoop* ExecService::session_loop_for_testing(const std::string& id) const {
    const auto session = find_session(id);
    return session ? session->loop : nullptr;
}

std::weak_ptr<const ExecStartRequestSpec> ExecService::waiting_start_for_testing(
    const std::shared_ptr<ExecRequestInterest>& interest,
    std::size_t* wire_bytes
) const {
    std::lock_guard<std::mutex> lock(mutex_);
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
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (admission_pumping_) {
            admission_requested_ = true;
            return;
        }
        admission_pumping_ = true;
    }

    for (;;) {
        std::vector<ExecAdmissionAction> actions;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            admission_requested_ = false;
            for (std::size_t index = 0U; index < starts_.size();) {
                const auto work = starts_[index];
                if (work->running) {
                    ++index;
                    continue;
                }

                const auto available = request_availability(work->lease);
                if (cancelled_.load() || work->interest->cancelled.load() || available.has_error) {
                    starts_.erase(starts_.begin() + index);
                    work->slot_reserved = false;
                    work->prepared.reset();
                    ExecAdmissionAction action;
                    action.kind = ExecAdmissionAction::Kind::Complete;
                    action.start = work;
                    action.outcome =
                        available.has_error
                            ? available
                            : catalog_error(
                                  cancelled_.load()
                                      ? remote_exec::contract::RpcErrorCode::DaemonUnavailable
                                      : remote_exec::contract::RpcErrorCode::RequestTimeout,
                                  cancelled_.load() ? "exec service is shutting down"
                                                    : "exec creation was cancelled"
                              );
                    actions.push_back(std::move(action));
                    continue;
                }

                std::size_t reserved = 0U;
                std::size_t same_reserved = 0U;
                std::size_t confirmed = 0U;
                std::size_t same_confirmed = 0U;
                std::size_t same_tentative = 0U;
                std::size_t same = 0U;
                for (const auto& start : starts_)
                    if (start->slot_reserved) {
                        ++reserved;
                        if (start->lease->owner == work->lease->owner)
                            ++same_reserved;
                        if (start->prepared) {
                            ++confirmed;
                            if (start->lease->owner == work->lease->owner)
                                ++same_confirmed;
                        } else if (start->lease->owner == work->lease->owner) {
                            ++same_tentative;
                        }
                    }
                for (const auto& entry : sessions_)
                    if (entry.second->owner == work->lease->owner)
                        ++same;
                const bool global_full = sessions_.size() + reserved >= max_open_sessions_;
                const bool owner_full = same + same_reserved >= owner_capacity_;

                if (!work->prepared) {
                    if (!global_full && !owner_full)
                        work->slot_reserved = true;
                    if (!work->owner_loop)
                        work->owner_loop = select_session_loop();
                    work->running = true;
                    ExecAdmissionAction action;
                    action.kind = ExecAdmissionAction::Kind::Launch;
                    action.start = work;
                    actions.push_back(std::move(action));
                    ++index;
                    continue;
                }

                if (global_full || owner_full) {
                    const bool global_full_without_tentative =
                        sessions_.size() + confirmed >= max_open_sessions_;
                    const bool owner_full_without_tentative =
                        same + same_confirmed >= owner_capacity_;
                    if ((global_full && !global_full_without_tentative)
                        || (owner_full && !owner_full_without_tentative)) {
                        ++index;
                        continue;
                    }

                    if (const auto victim = work->victim.lock()) {
                        const auto current = sessions_.find(victim->id);
                        if (current != sessions_.end() && current->second == victim) {
                            ++index;
                            continue;
                        }
                        work->victim.reset();
                    }

                    std::shared_ptr<ExecSession> victim;
                    for (const auto& entry : sessions_) {
                        const auto& session = entry.second;
                        if (session->owner != work->lease->owner || session->closing.load()
                            || session->retiring.load() || session->eviction_claimed.load()
                            || session->provisional())
                            continue;
                        const bool terminal = session->output->terminal_published();
                        const bool victim_terminal = victim && victim->output->terminal_published();
                        if (!victim || (terminal && !victim_terminal)
                            || (terminal == victim_terminal
                                && session->last_touched.load() < victim->last_touched.load()))
                            victim = session;
                    }
                    if (victim) {
                        work->victim = victim;
                        victim->eviction_claimed.store(true);
                        ExecAdmissionAction action;
                        action.kind = ExecAdmissionAction::Kind::Evict;
                        action.start = work;
                        action.session = victim;
                        actions.push_back(std::move(action));
                        ++index;
                        continue;
                    }

                    bool cleaning = false;
                    for (const auto& entry : sessions_)
                        if (entry.second->owner == work->lease->owner
                            && (entry.second->closing.load() || entry.second->retiring.load()
                                || entry.second->eviction_claimed.load()))
                            cleaning = true;
                    if (cleaning || same_confirmed || same_tentative) {
                        ++index;
                        continue;
                    }

                    starts_.erase(starts_.begin() + index);
                    work->slot_reserved = false;
                    work->prepared.reset();
                    ExecAdmissionAction action;
                    action.kind = ExecAdmissionAction::Kind::Complete;
                    action.start = work;
                    action.outcome = catalog_error(
                        remote_exec::contract::RpcErrorCode::ExecSessionLimitExceeded,
                        "too many open exec sessions"
                    );
                    action.outcome.error.quota.has = true;
                    action.outcome.error.quota.value.scope = owner_full ? "broker" : "daemon";
                    action.outcome.error.quota.value.resource = "sessions";
                    actions.push_back(std::move(action));
                    continue;
                }

                work->slot_reserved = true;
                if (!work->owner_loop)
                    work->owner_loop = select_session_loop();
                work->running = true;
                ExecAdmissionAction action;
                action.kind = ExecAdmissionAction::Kind::Launch;
                action.start = work;
                actions.push_back(std::move(action));
                ++index;
            }
        }

        for (const auto& action : actions) {
            switch (action.kind) {
            case ExecAdmissionAction::Kind::Launch:
                launch_start(action.start);
                break;
            case ExecAdmissionAction::Kind::Complete:
                deliver_start_result(action.start, action.outcome);
                break;
            case ExecAdmissionAction::Kind::Evict: {
                const bool detached = !action.session->output->has_subscribers();
                request_stop_session(
                    action.session,
                    detached,
                    remote_exec::wire::ExecCloseCause::CapacityEvicted
                );
                break;
            }
            }
        }

        bool repeat = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            repeat = admission_requested_;
            if (!repeat)
                admission_pumping_ = false;
        }
        if (!repeat)
            break;
    }
    check_owner_evictions();
}
void ExecService::request_stop_session(
    const std::shared_ptr<ExecSession>& session,
    bool discard,
    remote_exec::wire::ExecCloseCause cause
) {
    session->loop->post([this, session, discard, cause]() {
        stop_session(session, discard, cause);
    });
}
void ExecService::launch_start(const std::shared_ptr<ExecStartWork>& work) {
    const auto available = request_availability(work->lease);
    if (cancelled_.load() || work->interest->cancelled.load() || available.has_error) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto found = std::find(starts_.begin(), starts_.end(), work);
            if (found != starts_.end())
                starts_.erase(found);
            work->running = false;
            work->slot_reserved = false;
            work->prepared.reset();
        }
        deliver_start_result(
            work,
            available.has_error
                ? available
                : catalog_error(
                      cancelled_.load() ? remote_exec::contract::RpcErrorCode::DaemonUnavailable
                                        : remote_exec::contract::RpcErrorCode::RequestTimeout,
                      cancelled_.load() ? "exec service is shutting down"
                                        : "exec creation was cancelled"
                  )
        );
        admit_starts();
        return;
    }
    const bool combined = !work->prepared && work->slot_reserved;
    const bool preparing = !work->prepared && !combined;
    const bool posted = pool_->post([this, work, preparing, combined]() {
        std::shared_ptr<ExecLaunch> launch;
        std::shared_ptr<ExecStartRequestSpec> prepared;
        ExecRpcOutcome error;
        try {
#ifdef REMOTE_EXEC_CPP_TESTING
            if (start_worker_for_testing)
                start_worker_for_testing();
#endif
            error = request_availability(work->lease);
            if (!error.has_error && (cancelled_.load() || work->interest->cancelled.load()))
                error = catalog_error(
                    remote_exec::contract::RpcErrorCode::RequestTimeout,
                    "exec creation was cancelled"
                );
            // A queued pool job may outlive the connection which admitted it.
            if (!error.has_error) {
                const auto prepare_request = [this, &work]() {
                    // Capacity waits retain the validated spawn inputs alone.
                    const auto request = std::move(work->request);
                    const auto start = request.as_start();
                    if (!start)
                        throw ExecRequestFailure(
                            remote_exec::contract::RpcErrorCode::BadRequest,
                            "exec start requires a Start payload"
                        );
                    return prepare_exec_start_request(request_, *start);
                };
                if (preparing) {
                    prepared = std::make_shared<ExecStartRequestSpec>(prepare_request());
                } else if (combined) {
                    // The wire request is destroyed by prepare_request before
                    // process creation. Recheck lifetime after path validation.
                    auto spec = prepare_request();
                    error = request_availability(work->lease);
                    if (!error.has_error && (cancelled_.load() || work->interest->cancelled.load()))
                        error = catalog_error(
                            remote_exec::contract::RpcErrorCode::RequestTimeout,
                            "exec creation was cancelled"
                        );
                    if (!error.has_error) {
                        launch = spawn_session(std::move(spec), work->owner_loop);
#ifdef REMOTE_EXEC_CPP_TESTING
                        if (spawned_for_testing)
                            spawned_for_testing(launch->session->output);
#endif
                    }
                } else {
                    // Keep the nonempty prepared pointer as the existing spawn
                    // reservation, but consume its strings on this worker.
                    launch = spawn_session(std::move(*work->prepared), work->owner_loop);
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
            {
                std::lock_guard<std::mutex> lock(mutex_);
                work->running = false;
                work->prepared = prepared;
            }
            admit_starts();
            return;
        }
        if (!launch) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto found = std::find(starts_.begin(), starts_.end(), work);
                if (found != starts_.end())
                    starts_.erase(found);
                work->slot_reserved = false;
                work->prepared.reset();
            }
            deliver_start_result(work, error);
            admit_starts();
            return;
        }

        work->owner_loop->post([this, work, launch]() {
            const auto session = launch->session;
            bool installed = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto found = std::find(starts_.begin(), starts_.end(), work);
                const bool still_queued = found != starts_.end();
                if (still_queued)
                    starts_.erase(found);
                work->slot_reserved = false;
                work->prepared.reset();
                if (still_queued && !cancelled_.load() && !work->interest->cancelled.load()) {
                    session->owner = work->lease->owner;
                    session->creation = work->interest;
                    session->provisional_state.store(true);
                    sessions_[session->id] = session;
                    installed = true;
                }
            }
            if (!installed) {
                session->output->mark_discard();
                deliver_start_result(
                    work,
                    catalog_error(
                        cancelled_.load() ? remote_exec::contract::RpcErrorCode::DaemonUnavailable
                                          : remote_exec::contract::RpcErrorCode::RequestTimeout,
                        cancelled_.load() ? "exec service is shutting down"
                                          : "exec creation was cancelled"
                    )
                );
                admit_starts();
                return;
            }
            launch->session.reset(); // The service now owns physical cleanup.
            if (work->published)
                work->published(session->id);
            start_exit_waiter(session);
            attach_output(session);
            const auto available = request_availability(work->lease);
            ExecRpcOutcome response;
            if (cancelled_.load() || work->interest->cancelled.load() || available.has_error) {
                stop_session(
                    session,
                    true,
                    work->lease->availability() == MuxConnectionLease::Availability::OwnerExpired
                        ? remote_exec::wire::ExecCloseCause::OwnerExpired
                        : remote_exec::wire::ExecCloseCause::Cancelled
                );
                response = available.has_error
                               ? available
                               : catalog_error(
                                     cancelled_.load()
                                         ? remote_exec::contract::RpcErrorCode::DaemonUnavailable
                                         : remote_exec::contract::RpcErrorCode::RequestTimeout,
                                     cancelled_.load() ? "exec service is shutting down"
                                                       : "exec creation was cancelled"
                                 );
            } else {
                response = acknowledgement(session);
            }
            deliver_start_result(work, response);
            admit_starts();
        });
    });
    if (!posted) {
        // The retained start owns its one admission retry, including its spawn
        // reservation. Other admission wakes cannot submit it a second time.
        pool_->when_available([this, work]() { launch_start(work); });
    }
}
std::shared_ptr<ExecLaunch> ExecService::spawn_session(
    ExecStartRequestSpec spec,
    EventLoop* owner_loop
) {
    const auto launch = std::make_shared<ExecLaunch>();
    const auto session = launch->session;
    session->id = make_session_id();
    session->loop = owner_loop;
    validate_exec_workdir(spec.workdir);
#ifdef REMOTE_EXEC_CPP_TESTING
    if (process_for_testing)
        session->process = process_for_testing();
    else
#endif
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
    session->output->configure_io(session->loop, pool_);
    session->started_at_ms = platform::monotonic_ms();
    session->output_fd = session->process->output_fd();
    session->accepts_stdin = spec.tty_requested;
    session->last_touched.store(make_touch_order());
    return launch;
}
std::shared_ptr<ExecRequestInterest> ExecService::open_input_async(
    const remote_exec::wire::ExecWriteStart& request,
    const std::shared_ptr<MuxConnectionLease>& lease,
    const std::function<void(const std::shared_ptr<ExecControlWork>&)>& ready,
    const ExecCallback& done,
    unsigned long timeout_ms,
    EventLoop* request_loop,
    bool allow_legacy_interrupt_candidate
) {
    const auto interest = std::make_shared<ExecRequestInterest>();
    const auto work = std::make_shared<ExecControlWork>();
    work->allow_legacy_interrupt_candidate = allow_legacy_interrupt_candidate;
    work->deadline = platform::monotonic_ms() + timeout_ms;
    work->request_loop = request_loop ? request_loop : session_loops_.front();
    EventLoop* const callback_loop = work->request_loop;
    const auto request_done = [callback_loop, done](const ExecRpcOutcome& outcome) {
        deliver_exec_callback(callback_loop, done, outcome);
    };
    const auto request_ready = [callback_loop,
                                ready](const std::shared_ptr<ExecControlWork>& input) {
        run_on_loop(callback_loop, [ready, input]() { ready(input); });
    };
    const std::weak_ptr<ExecControlWork> weak = work;
    interest->wake = [this, weak]() {
        const auto input = weak.lock();
        if (!input)
            return;
        EventLoop* const loop = input->owner_loop.load();
        if (!loop)
            return;
        loop->post([this, weak]() {
            const auto input = weak.lock();
            if (!input)
                return;
            if (input->kind != ExecControlWork::Kind::Write)
                finish_input_async(input);
            else if (const auto session = input->session.lock())
                pump_controls(session);
        });
    };
    ExecRpcOutcome result;
    const auto session = authorized_session(request.daemon_session_id, lease, &result.error);
    if (!session) {
        result.has_error = true;
        request_done(result);
        return interest;
    }
    work->owner_loop.store(session->loop);
    session->loop->post(
        [this, request, request_ready, request_done, interest, timeout_ms, lease, work, session]() {
            if (interest->cancelled.load()) {
                request_done(catalog_error(
                    remote_exec::contract::RpcErrorCode::RequestTimeout,
                    "exec control was cancelled"
                ));
                return;
            }
            const auto available = request_availability(lease);
            if (available.has_error) {
                request_done(available);
                return;
            }
            if (session->retirement) {
                request_done(catalog_error(
                    remote_exec::contract::RpcErrorCode::UnknownSession,
                    "Unknown daemon session"
                ));
                return;
            }
            work->done = request_done;
            work->ready = request_ready;
            work->interest = interest;
            work->lease = lease;
            work->session = session;
            work->expected = request.content_bytes;
            if ((request.content_bytes || request.pty_size.has)
                && (session->close || session->process_exit)) {
                request_done(catalog_error(
                    session->process_exit ? remote_exec::contract::RpcErrorCode::ExecSessionExited
                                          : remote_exec::contract::RpcErrorCode::ExecSessionClosing,
                    ""
                ));
                return;
            }
            if (!request.pty_size.has) {
                if (request.content_bytes == 0U)
                    work->kind = ExecControlWork::Kind::Poll;
                else if (work->allow_legacy_interrupt_candidate && !session->accepts_stdin
                         && (request.content_bytes == 1U || request.content_bytes == 2U
                             || request.content_bytes == 6U))
                    work->kind = ExecControlWork::Kind::InterruptCandidate;
            }
            try {
                work->prepared =
                    std::make_shared<ExecWriteRequestSpec>(prepare_exec_write_request(request));
            } catch (...) {
                request_done(outcome_from_exception("exec/write", std::current_exception()));
                return;
            }
            session->last_touched.store(make_touch_order());
            if (work->kind != ExecControlWork::Kind::Write) {
                auto admitted = std::move(work->ready);
                admitted(work);
                return;
            }
            if (request.content_bytes && !session->accepts_stdin) {
                request_done(
                    catalog_error(remote_exec::contract::RpcErrorCode::InvalidNonPtyInput, "")
                );
                return;
            }
            if (session->controls.size() >= CONTROL_QUEUE_LIMIT) {
                request_done(busy_response());
                return;
            }
            const std::weak_ptr<ExecSession> weak = session;
            work->timer = session->loop->add_timer(
                platform::monotonic_ms() + std::min(timeout_ms, stdin_write_timeout_ms_),
                [this, weak, work](const EventLoop::TimerKey& fired) {
                    if (!work->timer.consume(fired))
                        return;
                    work->interest->cancelled.store(true);
                    if (const auto held = weak.lock())
                        pump_controls(held);
                }
            );
            session->controls.push_back(work);
            pump_controls(session);
        }
    );
    return interest;
}

void ExecService::write_input_async(
    const std::shared_ptr<ExecControlWork>& work,
    std::string bytes,
    const ExecCallback& consumed
) {
    const auto incoming = std::make_shared<std::string>(std::move(bytes));
    const auto request_loop = work->request_loop;
    const ExecCallback request_consumed = [request_loop, consumed](const ExecRpcOutcome& result) {
        deliver_exec_callback(request_loop, consumed, result);
    };
    EventLoop* loop = work->owner_loop.load();
    if (!loop)
        return;
    loop->post([this, work, incoming, request_consumed]() {
        auto bytes = std::move(*incoming);
        const auto session = work->session.lock();
        if (work->kind == ExecControlWork::Kind::InterruptCandidate) {
            if (work->phase == ExecControlWork::Phase::Finished || work->interest->cancelled.load())
                return;
            if (bytes.size() > work->expected - work->received) {
                ExecRpcOutcome failure = catalog_error(
                    remote_exec::contract::RpcErrorCode::BadRequest,
                    "exec input exceeds its declared length"
                );
                failure.error.details.set(
                    "reason",
                    remote_exec::id_tlv::ExtensionValue::string("stdin_length")
                );
                work->failure = std::make_shared<ExecRpcOutcome>(failure);
                finish_input_async(work);
                return;
            }
            work->carry.append(bytes);
            work->received += bytes.size();
            request_consumed(ExecRpcOutcome());
            return;
        }
        if (!session || session->controls.empty() || session->controls.front() != work)
            return;
        if (work->phase != ExecControlWork::Phase::Active || work->consumed
            || work->input_finished) {
            work->failure = std::make_shared<ExecRpcOutcome>(catalog_error(
                remote_exec::contract::RpcErrorCode::BadRequest,
                "exec input is not ready"
            ));
            work->interest->cancelled.store(true);
            pump_controls(session);
            return;
        }
        work->consumed = request_consumed;
        try {
            if (bytes.size() > work->expected - work->received)
                throw ExecRequestFailure(
                    remote_exec::contract::RpcErrorCode::BadRequest,
                    "exec input exceeds its declared length",
                    "stdin_length"
                );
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
                    throw ExecRequestFailure(
                        remote_exec::contract::RpcErrorCode::BadRequest,
                        "exec input is not valid UTF-8",
                        "stdin_utf8"
                    );
                for (std::size_t i = 1U; i < width && valid + i < bytes.size(); ++i)
                    if (!utf8_text::is_valid_sequence_byte(
                            lead,
                            i,
                            static_cast<unsigned char>(bytes[valid + i])
                        ))
                        throw ExecRequestFailure(
                            remote_exec::contract::RpcErrorCode::BadRequest,
                            "exec input is not valid UTF-8",
                            "stdin_utf8"
                        );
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
        } catch (...) {
            work->failure = std::make_shared<ExecRpcOutcome>(
                outcome_from_exception("exec/write", std::current_exception())
            );
            work->interest->cancelled.store(true);
            pump_controls(session);
        }
    });
}
void ExecService::finish_input_async(const std::shared_ptr<ExecControlWork>& work) {
    EventLoop* loop = work->owner_loop.load();
    if (!loop)
        return;
    loop->post([this, work]() {
        const auto session = work->session.lock();
        if (!session || session->retirement) {
            if (work->phase == ExecControlWork::Phase::Finished)
                return;
            work->phase = ExecControlWork::Phase::Finished;
            auto done = std::move(work->done);
            work->ready = {};
            work->consumed = {};
            done(catalog_error(
                remote_exec::contract::RpcErrorCode::UnknownSession,
                "Unknown daemon session"
            ));
            return;
        }
        if (work->kind != ExecControlWork::Kind::Write) {
            if (work->phase == ExecControlWork::Phase::Finished)
                return;
            work->phase = ExecControlWork::Phase::Finished;
            auto result = request_availability(work->lease);
            if (!result.has_error
                && (work->interest->cancelled.load() || platform::monotonic_ms() >= work->deadline))
                result = catalog_error(
                    remote_exec::contract::RpcErrorCode::RequestTimeout,
                    "exec input was cancelled or timed out"
                );
            if (!result.has_error && work->kind == ExecControlWork::Kind::InterruptCandidate) {
                if (work->failure)
                    result = *work->failure;
                else if (work->received != work->expected) {
                    result = catalog_error(
                        remote_exec::contract::RpcErrorCode::BadRequest,
                        "exec input is truncated"
                    );
                    result.error.details.set(
                        "reason",
                        remote_exec::id_tlv::ExtensionValue::string("stdin_length")
                    );
                } else if (session->close || session->process_exit)
                    result = catalog_error(
                        session->process_exit
                            ? remote_exec::contract::RpcErrorCode::ExecSessionExited
                            : remote_exec::contract::RpcErrorCode::ExecSessionClosing,
                        ""
                    );
                else {
                    const auto input = lowercase_ascii(std::move(work->carry));
                    if (input == "\x03" || input == "^c" || input == "ctrl+c" || input == "ctrl-c")
                        interrupt_session(session);
                    else
                        result = catalog_error(
                            remote_exec::contract::RpcErrorCode::InvalidNonPtyInput,
                            ""
                        );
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
            ExecRpcOutcome failure = catalog_error(
                remote_exec::contract::RpcErrorCode::BadRequest,
                "exec input is truncated or ends in incomplete UTF-8"
            );
            failure.error.details.set(
                "reason",
                remote_exec::id_tlv::ExtensionValue::string(
                    work->received != work->expected ? "stdin_length" : "stdin_utf8"
                )
            );
            work->failure = std::make_shared<ExecRpcOutcome>(failure);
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
    session->loop->cancel_timer(work->timer);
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
    const auto available = request_availability(work->lease);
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
            work->failure         ? *work->failure
            : available.has_error ? available
                                  : catalog_error(
                                        remote_exec::contract::RpcErrorCode::StdinWriteTimeout,
                                        "stdin control was cancelled or timed out"
                                    )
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
        write_native_input(session, work);
    } catch (...) {
        work->failure = std::make_shared<ExecRpcOutcome>(
            outcome_from_exception("exec/write", std::current_exception())
        );
        work->interest->cancelled.store(true);
        pump_controls(session);
    }
}
void ExecService::abandon_async(const std::string& id, const std::function<void()>& done) {
    const auto session = find_session(id);
    if (!session) {
        done();
        return;
    }
    session->loop->post([this, session, done]() {
        if (!session->retirement) {
            session->retirement = std::make_shared<ExecRetirementWork>();
            session->retiring.store(true);
        }
        session->retirement->done.push_back([done](const ExecRpcOutcome&) { done(); });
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
    session->closing.store(true);
    const std::weak_ptr<ExecSession> weak = session;
    session->close->interrupt_grace = session->loop->add_timer(
        platform::monotonic_ms() + INTERRUPT_GRACE_MS,
        [this, weak](const EventLoop::TimerKey& fired) {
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
        if (discard && !session->retirement) {
            session->retirement = std::make_shared<ExecRetirementWork>();
            session->retiring.store(true);
        }
        if (session->retirement)
            retire_session(session->id);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(session->handoff_mutex);
        if (session->creation)
            session->creation->cancelled.store(true);
    }
    if (!session->close) {
        session->close = std::make_shared<ExecCloseRequest>();
        session->close->cause = cause;
        session->closing.store(true);
    }
    session->close->interrupt_grace.cancel();
    if (discard) {
        if (!session->retirement) {
            session->retirement = std::make_shared<ExecRetirementWork>();
            session->retiring.store(true);
        }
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
        session->loop->cancel_timer(session->drain_timer);
    }
    session->output->mark_discard();
    stop_output_reader(session);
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
        } catch (...) {
            work->failure = std::current_exception();
        }
        session->loop->post([this, session, work]() {
            if (work->worker.joinable())
                work->worker.join();
            work->phase = ExecCleanupWork::Phase::Complete;
            if (work->failure) {
                const auto reason = exception_message(work->failure);
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "exec_cleanup",
                    "session=" + session->id + " process may still be running: " + reason
                );
                if (!session->process_exit) {
                    join_exit_waiter(session);
                    ProcessExitResult unknown;
                    unknown.failure = reason;
                    process_exited(session, unknown);
                }
            }
            drain_session(session);
            maybe_complete(session);
        });
    });
}
void ExecService::capture_output(const std::shared_ptr<ExecSession>& session) {
    const auto batch = session->capture;
    if (!batch)
        return;
    const bool capture_enabled = !session->capture_failure;
    session->output->enqueue_io(
        [session, batch, capture_enabled]() {
            if (capture_enabled && !batch->bytes.empty()
                && !session->output->append(std::move(batch->bytes)))
                throw std::runtime_error("exec replay rejected captured output");
        },
        [this, session, batch](std::exception_ptr append_failure) {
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
            if (batch->failure || append_failure) {
                if (batch->failure)
                    record_capture_failure(
                        session,
                        remote_exec::contract::ExecFailurePhase::OutputRead,
                        "read output: " + exception_message(batch->failure)
                    );
                if (append_failure)
                    record_capture_failure(
                        session,
                        remote_exec::contract::ExecFailurePhase::ReplayAppend,
                        "append output: " + exception_message(append_failure)
                    );
                stop_session(session, false);
            }
            update_output_interest(session);
            if (session->output_finish && !session->output_finished)
                drain_session(session);
            else
                maybe_complete(session);
        }
    );
    update_output_interest(session);
}
void ExecService::drain_session(const std::shared_ptr<ExecSession>& session) {
    if (session->output->discarded()) {
        // Output abandonment stops capture, but a later exit/cleanup event
        // must still advance the authoritative source retirement.
        maybe_complete(session);
        return;
    }
    drain_native_output(session);
    maybe_complete(session);
}
void ExecService::start_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    const std::weak_ptr<ExecSession> weak = session;
    EventLoop* const owner_loop = session->loop;
    session->exit_notification = std::make_shared<ExecExitNotification>();
    session->exit_notification->post = [this, weak, owner_loop](const ProcessExitResult& result) {
        owner_loop->post([this, weak, result]() {
            if (const auto held = weak.lock())
                process_exited(held, result);
        });
    };
    const std::weak_ptr<ExecExitNotification> notification = session->exit_notification;
    const auto observed = [notification](const ProcessExitResult& result) {
        if (const auto held = notification.lock()) {
            std::lock_guard<std::mutex> lock(held->mutex);
            if (held->post)
                held->post(result);
        }
    };
    if (session->process->observe_exit(observed))
        return;
    session->exit_waiter = std::thread([session, observed]() {
        ProcessExitResult result;
        try {
            session->process->wait_for_exit(&result.exit_code, &result.signal);
        } catch (...) {
            result.failure = exception_message(std::current_exception());
        }
        observed(result);
    });
}
void ExecService::join_exit_waiter(const std::shared_ptr<ExecSession>& session) {
    if (const auto notification = std::move(session->exit_notification)) {
        std::lock_guard<std::mutex> lock(notification->mutex);
        notification->post = {};
    }
    // The POSIX reaper remains responsible for waitpid after the session ends.
    if (session->exit_waiter.joinable()) {
        session->process->cancel_exit_wait();
        session->exit_waiter.join();
    }
}

void ExecService::process_exited(
    const std::shared_ptr<ExecSession>& session,
    const ProcessExitResult& result
) {
    if (session->process_exit)
        return;
    session->process_exit = std::make_shared<const ProcessExitResult>(result);
    session->process_exited.store(true);
    if (session->close)
        session->close->interrupt_grace.cancel();
    if (!result.failure.empty()) {
        record_capture_failure(
            session,
            remote_exec::contract::ExecFailurePhase::ProcessWait,
            result.failure,
            result.native_code
        );
        stop_session(session, false);
    }
    if (!session->output_finished && !session->output->discarded()) {
        session->drain_timer = session->loop->add_timer(
            platform::monotonic_ms() + session->process->post_exit_drain_ms(),
            [this, session](const EventLoop::TimerKey& fired) {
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
    finish_native_output(session, work);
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
        failure.error.message.clear();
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
    session->output->enqueue_io(
        [session]() {
            if (!session->output->finish_capture())
                throw std::runtime_error("exec replay capture did not finish");
        },
        [this, session, work](std::exception_ptr flush_failure) {
            if (flush_failure) {
                record_capture_failure(
                    session,
                    remote_exec::contract::ExecFailurePhase::ReplayFinalize,
                    "finalize output: " + exception_message(flush_failure)
                );
                remote_exec::wire::CaptureFailure failure;
                failure.error = *session->capture_failure;
                failure.error.message.clear();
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
        }
    );
}
void ExecService::stop_async(
    const std::string& id,
    const std::shared_ptr<MuxConnectionLease>& lease,
    remote_exec::wire::ExecCloseCause cause,
    const ExecCallback& done,
    EventLoop* request_loop
) {
    ExecRpcOutcome result;
    const auto session = authorized_session(id, lease, &result.error);
    EventLoop* const callback_loop =
        request_loop ? request_loop : (session ? session->loop : session_loops_.front());
    if (!session) {
        result.has_error = true;
        deliver_exec_callback(callback_loop, done, result);
        return;
    }
    session->loop->post([this, session, lease, cause, done, callback_loop]() {
        const auto available = request_availability(lease);
        if (available.has_error) {
            deliver_exec_callback(callback_loop, done, available);
            return;
        }
        stop_session(session, false, cause);
        deliver_exec_callback(callback_loop, done, ExecRpcOutcome());
    });
}
void ExecService::interrupt_async(
    const std::string& id,
    const std::shared_ptr<MuxConnectionLease>& lease,
    const ExecCallback& done,
    EventLoop* request_loop
) {
    ExecRpcOutcome result;
    const auto session = authorized_session(id, lease, &result.error);
    EventLoop* const callback_loop =
        request_loop ? request_loop : (session ? session->loop : session_loops_.front());
    if (!session) {
        result.has_error = true;
        deliver_exec_callback(callback_loop, done, result);
        return;
    }
    session->loop->post([this, session, lease, done, callback_loop]() {
        const auto available = request_availability(lease);
        if (available.has_error) {
            deliver_exec_callback(callback_loop, done, available);
            return;
        }
        if (session->retirement) {
            deliver_exec_callback(
                callback_loop,
                done,
                catalog_error(
                    remote_exec::contract::RpcErrorCode::UnknownSession,
                    "Unknown daemon session"
                )
            );
            return;
        }
        if (session->accepts_stdin) {
            deliver_exec_callback(
                callback_loop,
                done,
                catalog_error(
                    remote_exec::contract::RpcErrorCode::BadRequest,
                    "explicit interrupt is only valid for non-PTY sessions"
                )
            );
            return;
        }
        if (session->process_exit || session->close) {
            deliver_exec_callback(
                callback_loop,
                done,
                catalog_error(
                    session->process_exit ? remote_exec::contract::RpcErrorCode::ExecSessionExited
                                          : remote_exec::contract::RpcErrorCode::ExecSessionClosing,
                    ""
                )
            );
            return;
        }
        interrupt_session(session);
        deliver_exec_callback(callback_loop, done, acknowledgement(session));
    });
}
void ExecService::release_async(
    const std::string& id,
    const std::shared_ptr<MuxConnectionLease>& lease,
    const remote_exec::wire::ExecReleaseMode& mode,
    const ExecCallback& done,
    const std::weak_ptr<ExecCallback>& waiter,
    EventLoop* request_loop
) {
    ExecRpcOutcome result;
    const auto session = authorized_session(id, lease, &result.error);
    EventLoop* const callback_loop =
        request_loop ? request_loop : (session ? session->loop : session_loops_.front());
    const auto reply = [&done, &waiter, callback_loop](const ExecRpcOutcome& outcome) {
        if (done)
            deliver_exec_callback(callback_loop, done, outcome);
        else if (const auto current = waiter.lock())
            (*current)(outcome);
    };
    if (!session) {
        if (result.error.code == remote_exec::contract::RpcErrorCode::UnknownSession)
            reply(ExecRpcOutcome());
        else {
            result.has_error = true;
            reply(result);
        }
        return;
    }
    const ExecCallback routed_done = [callback_loop, done](const ExecRpcOutcome& outcome) {
        deliver_exec_callback(callback_loop, done, outcome);
    };
    session->loop->post([this, session, lease, mode, done, waiter, callback_loop, routed_done]() {
        const auto reply = [&done, &waiter, callback_loop](const ExecRpcOutcome& outcome) {
            if (done)
                deliver_exec_callback(callback_loop, done, outcome);
            else if (const auto current = waiter.lock())
                (*current)(outcome);
        };
        const auto available = request_availability(lease);
        if (available.has_error) {
            reply(available);
            return;
        }
        if (const auto final_offset = mode.as_committed()) {
            const auto terminal = session->output->terminal();
            if (!terminal || terminal->final_offset != *final_offset
                || !terminal->outcome.as_exited()) {
                reply(catalog_error(
                    remote_exec::contract::RpcErrorCode::BadRequest,
                    "release does not match committed source terminal"
                ));
                return;
            }
        }
        if (!session->retirement) {
            session->retirement = std::make_shared<ExecRetirementWork>();
            session->retiring.store(true);
        }
        if (done)
            session->retirement->done.push_back(routed_done);
        else {
            auto& waiters = session->retirement->waiters;
            waiters.erase(
                std::remove_if(
                    waiters.begin(),
                    waiters.end(),
                    [](const std::weak_ptr<ExecCallback>& entry) { return entry.expired(); }
                ),
                waiters.end()
            );
            if (!waiter.expired())
                waiters.push_back(waiter);
        }
        if (const auto cause = mode.as_abandon())
            stop_session(session, true, *cause);
        else
            retire_session(session->id);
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
        session->loop->cancel_timer(session->drain_timer);
    session->output->mark_discard();
    join_exit_waiter(session);
    stop_output_reader(session);
    join_output_reader(session);
    session->process->close_io();
    finish_retirement(session);
}
void ExecService::finish_retirement(const std::shared_ptr<ExecSession>& session) {
    const auto work = session->retirement;
    session->output->enqueue_io(
        [session]() {
            std::string failure;
            if (!session->output->discard_files(&failure))
                throw std::runtime_error(failure);
        },
        [this, session, work](std::exception_ptr failure) {
            ExecRpcOutcome result;
            if (failure) {
                const auto reason = exception_message(failure);
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "exec_cleanup",
                    "session=" + session->id + ": " + reason
                );
                result = catalog_error(remote_exec::contract::RpcErrorCode::Internal, reason);
            } else if (session->cleanup && session->cleanup->failure) {
                result = catalog_error(
                    remote_exec::contract::RpcErrorCode::Internal,
                    "exec process may still be running: "
                        + exception_message(session->cleanup->failure)
                );
            }
            if (result.has_error) {
                result.error.operation.has = true;
                result.error.operation.value = "exec_cleanup";
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                sessions_.erase(session->id);
            }
            for (const auto& done : work->done)
                done(result);
            for (const auto& waiter : work->waiters)
                if (const auto done = waiter.lock())
                    (*done)(result);
            work->done.clear();
            work->waiters.clear();
            admit_starts();
            check_owner_evictions();
        }
    );
}
void ExecService::evict_owner_async(const ExecOwner& owner, const std::function<void()>& done) {
    std::vector<std::shared_ptr<ExecSession>> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        owner_evictions_.push_back({owner, done});
        for (const auto& work : starts_)
            if (work->lease->owner == owner)
                work->interest->cancelled.store(true);
        for (const auto& entry : sessions_)
            if (entry.second->owner == owner)
                sessions.push_back(entry.second);
    }
    for (const auto& session : sessions)
        request_stop_session(session, true, remote_exec::wire::ExecCloseCause::OwnerExpired);
    admit_starts();
    check_owner_evictions();
}
void ExecService::check_owner_evictions() {
    std::vector<std::function<void()>> completed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = owner_evictions_.begin(); it != owner_evictions_.end();) {
            bool alive = false;
            for (const auto& work : starts_)
                if (work->lease->owner == it->first)
                    alive = true;
            for (const auto& entry : sessions_)
                if (entry.second->owner == it->first)
                    alive = true;
            if (alive)
                ++it;
            else {
                completed.push_back(std::move(it->second));
                it = owner_evictions_.erase(it);
            }
        }
    }
    for (const auto& done : completed)
        if (done)
            done();
}
void ExecService::cancel_all() {
    if (cancelled_.exchange(true))
        return;
    std::vector<std::shared_ptr<ExecSession>> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& work : starts_)
            work->interest->cancelled.store(true);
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
        stop_output_reader(session);
        session->process->cancel_output();
        session->output->stop_io();
        if (session->cleanup && session->cleanup->worker.joinable())
            session->cleanup->worker.join();
        if (!session->cleanup && !session->output->terminal()) {
            try {
                session->process->terminate();
            } catch (...) {
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "exec_cleanup",
                    "session=" + session->id + ": " + exception_message(std::current_exception())
                );
            }
        }
        join_exit_waiter(session);
        join_output_reader(session);
        if (session->output_finish && session->output_finish->worker.joinable())
            session->output_finish->worker.join();
        session->process->close_io();
        // Production stops loop threads before final teardown; pending reader
        // handoffs are released while the loop is still alive in normal stop.
        detach_output(session);
        session->output->mark_discard();
    }
    // This is shutdown-only and runs after owner loops have stopped. Pending
    // starts are completed or remain owned by already accepted pool work.
    admit_starts();
}

ExecRpcOutcome ExecService::acknowledgement(const std::shared_ptr<ExecSession>& session) const {
    ExecRpcOutcome outcome;
    outcome.response.daemon_session_id = session->id;
    outcome.response.daemon_instance_id = daemon_instance_id_;
    return outcome;
}

ExecRpcOutcome ExecService::disabled_response() const {
    return catalog_error(
        remote_exec::contract::RpcErrorCode::ExecDisabled,
        "command execution is disabled by daemon config"
    );
}

ExecRpcOutcome ExecService::busy_response() const {
    return catalog_error(remote_exec::contract::RpcErrorCode::DaemonBusy, "exec service is busy");
}

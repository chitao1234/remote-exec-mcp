#pragma once

#include <cstdint>
#include <mutex>

#include <deque>
#include <exception>
#include <thread>

#include "exec/exec_service.h"
#include "exec/process_session.h"
#include "rpc/rpc_failure.h"

struct ExecCloseRequest;
struct ExecFinalizeWork;
struct ExecReaderWork;
struct ExecRetirementWork;

struct ExecControlWork {
    enum class Kind : std::uint8_t { Write, Poll, InterruptCandidate };
    enum class Phase : std::uint8_t { Queued, Active, WaitingPool, Running, Finished };
    std::shared_ptr<ExecWriteRequestSpec> prepared;
    ExecCallback done;
    std::function<void(const std::shared_ptr<ExecControlWork>&)> ready;
    ExecCallback consumed;
    EventLoop* request_loop = nullptr;
    std::shared_ptr<ExecRpcOutcome> failure;
    std::weak_ptr<ExecSession> session;
    std::atomic<EventLoop*> owner_loop{nullptr};
    std::uint64_t expected = 0U;
    std::uint64_t received = 0U;
    std::string carry;
    bool last_was_cr = false;
    bool input_finished = false;
    bool allow_legacy_interrupt_candidate = false;
    Kind kind = Kind::Write;
    std::uint64_t deadline = 0U;
    std::atomic<bool> input_started{false};
    std::shared_ptr<ExecRequestInterest> interest;
    std::shared_ptr<MuxConnectionLease> lease;
    std::size_t offset = 0U;
    Phase phase = Phase::Queued;
    EventLoop::Timer timer;
};

struct ExecCaptureBatch {
    std::string bytes;
    bool eof = false;
    std::exception_ptr failure;
    std::shared_ptr<ExecCaptureAcceptance> acceptance;
};
struct ExecCleanupWork {
    enum class Phase : std::uint8_t { Running, Complete };
    Phase phase = Phase::Running;
    std::thread worker;
    std::exception_ptr failure;
};

struct ExecExitNotification;

struct ExecSession {
    std::string id;
    EventLoop* loop = nullptr;
    ExecOwner owner;
    std::mutex handoff_mutex;
    std::shared_ptr<ExecRequestInterest> creation;
    std::atomic<bool> provisional_state{false};
    bool provisional() const { return provisional_state.load(); }
    std::unique_ptr<ProcessSession> process;
    std::shared_ptr<ExecReplayLog> output;
    std::atomic<std::uint64_t> last_touched{0U};
    std::uint64_t started_at_ms = 0U;
    bool accepts_stdin = false; // Immutable launch capability, not a lifecycle mirror.
    bool output_finished = false;
    std::atomic<bool> process_exited{false};
    std::atomic<bool> closing{false};
    std::atomic<bool> retiring{false};
    std::atomic<bool> eviction_claimed{false};
    std::shared_ptr<const ProcessExitResult> process_exit;
    std::shared_ptr<ExecCloseRequest> close;
    std::shared_ptr<ExecCaptureBatch> capture;
    std::shared_ptr<ExecCleanupWork> cleanup;
    std::shared_ptr<ExecCleanupWork> output_finish;
    std::shared_ptr<ExecFinalizeWork> finalize;
    std::shared_ptr<ExecRetirementWork> retirement;
    std::shared_ptr<ExecReaderWork> reader;
    std::shared_ptr<const remote_exec::wire::ErrorReply> capture_failure;
    int output_fd = -1;
    bool output_registered = false;
    EventLoop::Timer drain_timer;
    std::string decode_carry;
    std::thread exit_waiter;
    std::shared_ptr<ExecExitNotification> exit_notification;
    std::deque<std::shared_ptr<ExecControlWork>> controls;
};

namespace exec_service_detail {

ExecRpcOutcome catalog_error(remote_exec::contract::RpcErrorCode code, const std::string& message);
ExecRpcOutcome request_availability(const std::shared_ptr<MuxConnectionLease>& lease);
ExecRpcOutcome outcome_from_exception(const char* route, const std::exception_ptr& error);

} // namespace exec_service_detail

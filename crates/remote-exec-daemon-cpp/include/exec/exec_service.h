#pragma once

#include <mutex>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/event_loop.h"
#include "exec/exec_replay_root.h"
#include "exec/exec_types.h"
#include "generated/contract.h"
#include "generated/wire_types.h"
#include "rpc/rpc_failure.h"
#include "runtime/route_context.h"

class BlockingPool;
struct ExecSession;
struct ExecLaunch;
struct ExecStartRequestSpec;
struct ExecWriteRequestSpec;
struct MuxBrokerOwner;
struct MuxConnectionLease;
using ExecOwner = std::shared_ptr<MuxBrokerOwner>;
struct ExecControlWork;
struct ExecCleanupWork;
struct ExecStartWork;
struct ProcessExitResult;
class ProcessSession;
struct ExecRequestInterest {
    std::atomic<bool> cancelled{false};
    std::function<void()> wake;
    void cancel() {
        cancelled.store(true);
        if (wake)
            wake();
    }
};

struct ExecRpcOutcome {
    ExecRpcOutcome() : has_error(false), response(), error() {}

    bool has_error;
    remote_exec::wire::ExecControlResponse response;
    RpcFailure error;
};

using ExecCallback = std::function<void(const ExecRpcOutcome&)>;

// Coordinates global admission under its registry mutex. Each exec session
// advances on its selected loop. Process spawn and blocking writes use the pool.
class ExecService {
public:
    ExecService(
        const ExecRequestContext& request_context,
        const std::string& target,
        const std::string& daemon_instance_id,
        unsigned long stdin_write_timeout_ms,
        unsigned long max_open_sessions,
        bool allow_exec,
        EventLoop* default_session_loop,
        BlockingPool* pool,
        const ExecReplayConfig& exec_replay,
        const std::string& replay_daemon_id,
        unsigned long max_sessions_per_owner = 0UL,
        std::vector<EventLoop*> session_loops = {}
    );
    ~ExecService();

    // Consumes the request. Completion may run on the caller or selected session loop.
    std::shared_ptr<ExecRequestInterest> start_async(
        remote_exec::wire::ExecOpen request,
        const std::shared_ptr<MuxConnectionLease>& lease,
        const ExecCallback& done,
        EventLoop* request_loop = nullptr,
        const std::function<void(const std::string&)>& published = {}
    );
    void evict_owner_async(const ExecOwner& owner, const std::function<void()>& done);
    // Queues only metadata. ready grants the single physical input owner for
    // this finite request; the mux loop supplies one bounded block at a time.
    std::shared_ptr<ExecRequestInterest> open_input_async(
        const remote_exec::wire::ExecWriteStart& request,
        const std::shared_ptr<MuxConnectionLease>& lease,
        const std::function<void(const std::shared_ptr<ExecControlWork>&)>& ready,
        const ExecCallback& done,
        unsigned long timeout_ms = DEFAULT_REQUEST_TIMEOUT_MS,
        EventLoop* request_loop = nullptr,
        bool allow_legacy_interrupt_candidate = false
    );
    void write_input_async(
        const std::shared_ptr<ExecControlWork>& input,
        std::string bytes,
        const ExecCallback& consumed
    );
    void finish_input_async(const std::shared_ptr<ExecControlWork>& input);
    // Stop and retire a creation that was never handed to its broker. Completion
    // remains service-owned even when its request/connection has disappeared.
    void abandon_async(const std::string& session_id, const std::function<void()>& done = {});
    void stop_async(
        const std::string& id,
        const std::shared_ptr<MuxConnectionLease>& lease,
        remote_exec::wire::ExecCloseCause cause,
        const ExecCallback& done,
        EventLoop* request_loop = nullptr
    );
    void interrupt_async(
        const std::string& id,
        const std::shared_ptr<MuxConnectionLease>& lease,
        const ExecCallback& done,
        EventLoop* request_loop = nullptr
    );
    void release_async(
        const std::string& id,
        const std::shared_ptr<MuxConnectionLease>& lease,
        const remote_exec::wire::ExecReleaseMode& mode,
        const ExecCallback& done,
        const std::weak_ptr<ExecCallback>& waiter = {},
        EventLoop* request_loop = nullptr
    );
    bool adopt_session(
        const std::string& session_id,
        const std::shared_ptr<MuxConnectionLease>& lease
    );

    void cancel_all();

    // A single registry lookup authorizes a source and returns its output.
    // Creation responsibility remains with the Start guard until Takeover;
    // access by its owner does not implicitly adopt it.
    std::shared_ptr<ExecReplayLog> authorized_output(
        const std::string& id,
        const std::shared_ptr<MuxConnectionLease>& lease,
        RpcFailure* error
    ) const;
    // Internal creation/test access; ordinary Resume uses authorized_output.
    std::shared_ptr<ExecReplayLog> find_output(const std::string& id) const;
#ifdef REMOTE_EXEC_CPP_TESTING
    std::function<void(const std::shared_ptr<ExecReplayLog>&)> spawned_for_testing;
    std::function<std::unique_ptr<ProcessSession>()> process_for_testing;
    std::function<void()> start_worker_for_testing;
    // Call on the session loop, after the real exit waiter publishes its result.
    bool process_exited_for_testing(const std::string& id) const;
    EventLoop* session_loop_for_testing(const std::string& id) const;
    // Call on the session loop. Only waiting preparations are observable;
    // workers own and may mutate a running start's payload.
    std::weak_ptr<const ExecStartRequestSpec> waiting_start_for_testing(
        const std::shared_ptr<ExecRequestInterest>& interest,
        std::size_t* wire_bytes
    ) const;
#endif

    ExecService(const ExecService&) = delete;
    ExecService& operator=(const ExecService&) = delete;

private:
    // Called with mutex_ held.
    EventLoop* select_session_loop();
    ExecRpcOutcome start_availability(const ExecStartWork& work) const;
    void admit_starts(
        const std::shared_ptr<ExecStartWork>& prepared_here = {},
        std::shared_ptr<ExecStartRequestSpec> spec = {}
    );
    void submit_start(
        const std::shared_ptr<ExecStartWork>& work,
        void (ExecService::*stage)(const std::shared_ptr<ExecStartWork>&)
    );
    void fail_start(const std::shared_ptr<ExecStartWork>& work, const ExecRpcOutcome& error);
    void prepare_start(const std::shared_ptr<ExecStartWork>& work);
    void launch_start(const std::shared_ptr<ExecStartWork>& work);
    void pump_controls(const std::shared_ptr<ExecSession>& session);
    void write_native_input(
        const std::shared_ptr<ExecSession>& session,
        const std::shared_ptr<ExecControlWork>& work
    );
    void finish_control(const std::shared_ptr<ExecSession>& session, const ExecRpcOutcome& result);
    void complete_input_chunk(const std::shared_ptr<ExecSession>& session);

    void update_output_interest(const std::shared_ptr<ExecSession>& session);
    void interrupt_session(const std::shared_ptr<ExecSession>& session);
    void stop_session(
        const std::shared_ptr<ExecSession>& session,
        bool discard,
        remote_exec::wire::ExecCloseCause cause = remote_exec::wire::ExecCloseCause::Abandoned
    );
    void request_stop_session(
        const std::shared_ptr<ExecSession>& session,
        bool discard,
        remote_exec::wire::ExecCloseCause cause
    );
    void cleanup_process(const std::shared_ptr<ExecSession>& session);
    void abandon_output(const std::shared_ptr<ExecSession>& session);
    void maybe_complete(const std::shared_ptr<ExecSession>& session);
    bool session_retired(const std::shared_ptr<ExecSession>& session) const;
    void retire_session(const std::shared_ptr<ExecSession>& session);
    std::shared_ptr<ExecSession> find_session(const std::string& id) const;
    std::shared_ptr<ExecSession> authorized_session(
        const std::string& id,
        const std::shared_ptr<MuxConnectionLease>& lease,
        RpcFailure* error
    ) const;
    std::shared_ptr<ExecLaunch> spawn_session(ExecStartRequestSpec spec, EventLoop* owner_loop);
    void drain_session(const std::shared_ptr<ExecSession>& session);
    void drain_native_output(const std::shared_ptr<ExecSession>& session);
    void capture_output(const std::shared_ptr<ExecSession>& session);
    void attach_output(const std::shared_ptr<ExecSession>& session);
    void start_exit_waiter(const std::shared_ptr<ExecSession>& session);
    void process_exited(
        const std::shared_ptr<ExecSession>& session,
        const ProcessExitResult& result
    );
    void finish_output(const std::shared_ptr<ExecSession>& session);
    void finish_native_output(
        const std::shared_ptr<ExecSession>& session,
        const std::shared_ptr<ExecCleanupWork>& work
    );
    void stop_output_reader(const std::shared_ptr<ExecSession>& session);
    void join_output_reader(const std::shared_ptr<ExecSession>& session);
    void record_capture_failure(
        const std::shared_ptr<ExecSession>& session,
        remote_exec::contract::ExecFailurePhase phase,
        const std::string& message,
        int native_code = 0
    );
    void join_exit_waiter(const std::shared_ptr<ExecSession>& session);
    void detach_output(const std::shared_ptr<ExecSession>& session);
    void check_owner_evictions();
    ExecRpcOutcome acknowledgement(const std::shared_ptr<ExecSession>& session) const;
    ExecRpcOutcome disabled_response() const;
    ExecRpcOutcome busy_response() const;

    ExecRequestContext request_;
    std::string target_;
    std::string daemon_instance_id_;
    unsigned long stdin_write_timeout_ms_;
    unsigned long max_open_sessions_;
    bool allow_exec_;
    std::vector<EventLoop*> session_loops_;
    std::size_t next_session_loop_;
    BlockingPool* pool_;
    ExecReplayRoot replay_root_;

    mutable std::mutex mutex_;
    std::map<std::string, std::shared_ptr<ExecSession>> sessions_;
    std::vector<std::shared_ptr<ExecStartWork>> starts_;
    unsigned long owner_capacity_;
    std::vector<std::pair<ExecOwner, std::function<void()>>> owner_evictions_;

    std::atomic<bool> cancelled_;
};

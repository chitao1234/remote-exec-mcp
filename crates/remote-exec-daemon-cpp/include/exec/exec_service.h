#pragma once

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
#include "platform/basic_mutex.h"
#include "runtime/route_context.h"

class BlockingPool;
struct ExecSession;
struct ExecStartRequestSpec;
struct ExecWriteRequestSpec;
struct MuxBrokerOwner;
using ExecOwner = std::shared_ptr<MuxBrokerOwner>;
struct ExecControlWork;
struct ExecStartWork;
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
    remote_exec::wire::Error error;
};

using ExecCallback = std::function<void(const ExecRpcOutcome&)>;

// Owns command sessions and advances them from one loop. Process spawn and
// stdin writes run on the blocking pool; output, exit detection, and termination
// completion run on the session loop.
class ExecService {
public:
    ExecService(
        const ExecRequestContext& request_context,
        const std::string& target,
        const std::string& daemon_instance_id,
        unsigned long stdin_write_timeout_ms,
        unsigned long max_open_sessions,
        bool allow_exec,
        EventLoop* session_loop,
        BlockingPool* pool,
        const ExecReplayConfig& exec_replay,
        const std::string& replay_daemon_id,
        unsigned long max_sessions_per_owner = 0UL
    );
    ~ExecService();

    // Completion runs on the session loop.
    void start_async(const remote_exec::wire::ExecStartRequest& request, const ExecCallback& done);
    std::shared_ptr<ExecRequestInterest> start_async(
        const remote_exec::wire::ExecStartRequest& request,
        const ExecOwner& owner,
        const ExecCallback& done
    );
    void evict_owner_async(const ExecOwner& owner, const std::function<void()>& done);
    void set_retired_callback(const std::function<void(const std::string&)>& callback);
    void set_owner_capacity(unsigned long limit);
    std::shared_ptr<ExecRequestInterest> write_async(
        const remote_exec::wire::ExecWriteRequest& request,
        const ExecCallback& done,
        unsigned long timeout_ms = DEFAULT_REQUEST_TIMEOUT_MS
    );
    // Stop and retire a creation that was never handed to its broker. Completion
    // remains service-owned even when its request/connection has disappeared.
    void abandon_async(const std::string& session_id, const std::function<void()>& done);
    void stop_async(
        const std::string& id,
        const ExecOwner& owner,
        remote_exec::wire::ExecCloseCause cause,
        const ExecCallback& done
    );
    void activity_async(const std::string& id, const ExecOwner& owner, const ExecCallback& done);
    void release_async(
        const std::string& id,
        const ExecOwner& owner,
        const remote_exec::wire::ExecReleaseMode& mode,
        const ExecCallback& done
    );
    bool adopt_session(const std::string& session_id, const ExecOwner& owner);

    void cancel_all();
    bool supports_pty() const;

    // Pushed-output access used by mux attach streams. Both are safe to call
    // from a connection loop.
    std::shared_ptr<ExecReplayLog> find_output(const std::string& id) const;

    ExecService(const ExecService&) = delete;
    ExecService& operator=(const ExecService&) = delete;

private:
    void admit_starts();
    void launch_start(const std::shared_ptr<ExecStartWork>& work);
    void pump_controls(const std::shared_ptr<ExecSession>& session);
    void finish_control(const std::shared_ptr<ExecSession>& session, const ExecRpcOutcome& result);
    void update_output_interest(const std::shared_ptr<ExecSession>& session);
    void stop_session(
        const std::shared_ptr<ExecSession>& session,
        bool discard,
        remote_exec::wire::ExecCloseCause cause = remote_exec::wire::ExecCloseCause::Abandoned
    );
    void cleanup_process(const std::shared_ptr<ExecSession>& session);
    void abandon_output(const std::shared_ptr<ExecSession>& session);
    void maybe_complete(const std::shared_ptr<ExecSession>& session);
    void retire_session(const std::string& id);
    void finish_retirement(const std::shared_ptr<ExecSession>& session);
    std::shared_ptr<ExecSession> find_session(const std::string& id) const;
    std::shared_ptr<ExecSession> spawn_session(const ExecStartRequestSpec& spec);
    void drain_session(const std::shared_ptr<ExecSession>& session);
    void capture_output(const std::shared_ptr<ExecSession>& session);
    void attach_output(const std::shared_ptr<ExecSession>& session);
    void start_exit_waiter(const std::shared_ptr<ExecSession>& session);
    void join_exit_waiter(const std::shared_ptr<ExecSession>& session);
    void detach_output(const std::shared_ptr<ExecSession>& session);
    void check_owner_evictions();
    ExecRpcOutcome acknowledgement(
        const std::shared_ptr<ExecSession>& session,
        const std::vector<ExecSessionWarning>& warnings = {}
    ) const;
    ExecRpcOutcome disabled_response() const;
    ExecRpcOutcome busy_response() const;

    ExecRequestContext request_;
    std::string target_;
    std::string daemon_instance_id_;
    unsigned long stdin_write_timeout_ms_;
    unsigned long max_open_sessions_;
    bool allow_exec_;
    EventLoop* session_loop_;
    BlockingPool* pool_;
    ExecReplayRoot replay_root_;

    mutable BasicMutex mutex_;
    std::map<std::string, std::shared_ptr<ExecSession>> sessions_;
    std::vector<std::shared_ptr<ExecStartWork>> starts_;
    unsigned long owner_capacity_;
    std::function<void(const std::string&)> retired_callback_;
    std::vector<std::pair<ExecOwner, std::function<void()>>> owner_evictions_;

    std::atomic<bool> cancelled_;
};

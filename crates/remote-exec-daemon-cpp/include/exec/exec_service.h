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
struct ExecTerminationWaiter;
struct ExecStartRequestSpec;
struct ExecWriteRequestSpec;

struct ExecRpcOutcome {
    ExecRpcOutcome() : has_error(false), response(), error() {}

    bool has_error;
    remote_exec::wire::ExecControlResponse response;
    remote_exec::wire::Error error;
};

using ExecCallback = std::function<void(const ExecRpcOutcome&)>;
using ExecTerminateCallback = std::function<void(bool, const std::string&)>;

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
        const std::string& replay_daemon_id
    );
    ~ExecService();

    // Completion runs on the session loop.
    void start_async(const remote_exec::wire::ExecStartRequest& request, const ExecCallback& done);
    void write_async(const remote_exec::wire::ExecWriteRequest& request, const ExecCallback& done);
    void terminate_async(const std::string& session_id, const ExecTerminateCallback& done);
    // Stop and retire a creation that was never handed to its broker. Completion
    // remains service-owned even when its request/connection has disappeared.
    void abandon_async(const std::string& session_id, const std::function<void()>& done);
    void touch_session(const std::string& session_id);

    void tick();
    void cancel_all();
    bool supports_pty() const;

    // Pushed-output access used by mux attach streams. Both are safe to call
    // from a connection loop.
    std::shared_ptr<ExecReplayLog> find_output(const std::string& id) const;
    void retire_finished(const std::string& id);

    ExecService(const ExecService&) = delete;
    ExecService& operator=(const ExecService&) = delete;

private:
    struct StartReservation;

    void start_prologue(const ExecStartRequestSpec& spec, const ExecCallback& done);
    void write_prologue(const ExecWriteRequestSpec& spec, const ExecCallback& done);
    std::shared_ptr<ExecSession> find_session(const std::string& id) const;
    void retire_session(const std::string& id, bool abandoned);
    std::shared_ptr<ExecSession> spawn_session(const ExecStartRequestSpec& spec);
    bool reserve_start_slot();
    bool acquire_control_slot(const std::shared_ptr<ExecSession>& session);
    void release_control_slot(const std::shared_ptr<ExecSession>& session);
    void drain_all();
    void drain_session(const std::shared_ptr<ExecSession>& session);
    void complete_terminations(const std::shared_ptr<ExecSession>& session);
    void attach_output(const std::shared_ptr<ExecSession>& session);
    void start_exit_waiter(const std::shared_ptr<ExecSession>& session);
    void join_exit_waiter(const std::shared_ptr<ExecSession>& session);
    void detach_output(const std::shared_ptr<ExecSession>& session);
    ExecRpcOutcome acknowledgement(
        const std::shared_ptr<ExecSession>& session,
        const std::vector<ExecSessionWarning>& warnings = std::vector<ExecSessionWarning>()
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
    unsigned long pending_starts_;

    // Session-loop-only state.
    std::map<std::uint64_t, std::shared_ptr<ExecTerminationWaiter>> terminations_;
    std::uint64_t next_termination_id_;
    std::atomic<bool> cancelled_;
};

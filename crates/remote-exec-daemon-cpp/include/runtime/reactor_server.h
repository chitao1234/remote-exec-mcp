#pragma once

#include <mutex>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/config.h"
#include "core/event_loop.h"
#include "core/reconnect_diagnostics.h"
#include "core/stream.h"
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
#include "exec/transcript_store.h"
#endif
#include "platform/socket.h"
#include "runtime/app_state.h"

class EventLoop;
class BlockingPool;
class ExecService;
class MuxService;
class TlsContext;
struct ReverseConn;

// Reactor-based daemon core. The listener lives on shard 0 and hands accepted
// connections to the shard that will own them. On Winsock 1.1 each shard uses
// select() sets. Every accepted connection speaks yamux directly.
class MuxRpc;

class ReactorServer {
public:
    explicit ReactorServer(const DaemonConfig& config);
    ~ReactorServer();

    bool start(std::string* error);
    void run();
    void request_stop();

    unsigned short bound_port() const;
    const DaemonConfig& config() const;
    const AppMetadata& metadata() const;
    std::size_t shard_count() const;
#ifdef REMOTE_EXEC_CPP_TESTING
    EventLoop* loop_for_testing(std::size_t shard) { return loops_.at(shard).get(); }
    void shard_closed_for_testing(const std::function<void(std::size_t)>& callback) {
        shard_closed_for_testing_ = callback;
    }
#endif

    ReactorServer(const ReactorServer&) = delete;
    ReactorServer& operator=(const ReactorServer&) = delete;

private:
    void accept_ready();
    void on_mux_conn_closed(std::size_t shard);
    void stop_loops();
    void stop_shard(std::size_t shard);
    void finalize();
    void schedule_reverse_connect();
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    void schedule_transcript_maintenance();
#endif
    void start_reverse_connect();
    void reverse_attempt_finished(bool success);
    void reverse_candidate_failed(
        std::size_t candidate,
        const std::string& address,
        const std::string& reason,
        bool rejected
    );
    void reverse_candidate_activated(std::size_t candidate, const std::string& address);
    bool assign_shard(std::size_t* shard);
    void resume_listener();

    DaemonConfig config_;
    AppMetadata metadata_;
    AppSandboxState sandbox_;
    // Declared before loops_ so late loop callbacks can still observe shutdown.
    std::atomic<bool> shutting_down_;
    std::vector<std::unique_ptr<EventLoop>> loops_;
    std::vector<std::thread> loop_threads_;
    std::unique_ptr<BlockingPool> pool_;
    friend struct ReverseConn;

    std::shared_ptr<TlsContext> tls_server_context_;
    std::shared_ptr<TlsContext> tls_client_context_;
    std::unique_ptr<ExecService> exec_;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    std::shared_ptr<TranscriptStore> transcript_store_;
#endif
    std::unique_ptr<MuxRpc> mux_rpc_;
    std::unique_ptr<MuxService> mux_;
    UniqueSocket listener_;
    std::mutex connections_mutex_;
    std::vector<std::size_t> shard_connections_;
    std::size_t next_shard_;
    std::uint64_t next_connection_id_;
    unsigned short bound_port_;
    bool listener_paused_;
    bool finalized_;
    bool reverse_mux_active_;
    bool reverse_mux_connect_in_progress_;
    EventLoop::Timer reverse_retry_timer_;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    EventLoop::Timer transcript_maintenance_timer_;
#endif
    std::uint64_t next_reverse_id_;
    std::vector<std::weak_ptr<ReverseConn>> reverse_connections_;
    std::vector<ReconnectDiagnostics> reverse_diagnostics_;
    std::size_t selected_reverse_candidate_;
#ifdef REMOTE_EXEC_CPP_TESTING
    std::function<void(std::size_t)> shard_closed_for_testing_;
#endif
};

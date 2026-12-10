#pragma once

#include <mutex>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mux/mux_session.h"

class BlockingPool;
class EventLoop;
class ExecService;
class MuxConnection;
class Stream;

// Owns listener-side yamux connections and the per-broker current connection.
// A committed Activate for the same broker closes the previous connection.
class MuxService {
public:
    MuxService(
        const DaemonConfig& config,
        const AppMetadata& metadata,
        ExecService* exec,
        BlockingPool* pool,
        const std::vector<EventLoop*>& loops,
        const std::function<void(std::size_t)>& on_listener_closed,
        const MuxRpc* mux_rpc = nullptr
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
        ,
        std::shared_ptr<TranscriptStore> transcript_store = {}
#endif
    );
    ~MuxService();

    // Called on the shard loop that owns the adopted stream.
    // Returns false only when the connection could not be adopted. Once true,
    // MuxService owns the stream and reports closure through its callbacks.
    bool adopt(
        std::uint64_t id,
        std::size_t shard,
        const std::shared_ptr<Stream>& stream,
        const std::string& initial_input
    );

    // Adopt one reverse connection on shard 0. Activation is reported once its
    // valid Activate reply is transport-owned; closure retains its own callback.
    void adopt_reverse(
        std::uint64_t id,
        const std::shared_ptr<Stream>& stream,
        const std::function<void(bool, const std::string&)>& on_closed,
        const std::function<void()>& on_activated = {}
    );
    void close_all();
    void close_shard(std::size_t shard);
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    // Value-only work for the existing blocking pool, independent of sessions.
    std::function<void()> transcript_maintenance() const;
#endif

    // Connection callbacks.
    std::shared_ptr<MuxConnectionLease> observe(const std::string& principal);
    std::shared_ptr<MuxConnectionLease> activate(
        std::uint64_t id,
        const std::string& principal,
        const std::shared_ptr<MuxConnectionLease>& observed
    );
    void on_closed(std::uint64_t id, const std::string& failure = {});
    void on_activated(std::uint64_t id);
#ifdef REMOTE_EXEC_CPP_TESTING
    void expire_detached_forwards_for_testing(std::uint64_t now_ms);
    void expire_owners_for_testing(std::uint64_t now_ms);
#endif

    MuxService(const MuxService&) = delete;
    MuxService& operator=(const MuxService&) = delete;

private:
    struct ReverseCallbacks {
        std::function<void(bool, const std::string&)> closed;
        std::function<void()> activated;
    };
    bool adopt_internal(
        std::uint64_t id,
        std::size_t shard,
        const std::shared_ptr<Stream>& stream,
        const std::string& initial_input,
        const ReverseCallbacks* reverse
    );

    const std::size_t max_connections_;
    const std::uint64_t broker_disconnect_ttl_ms_;
    ExecService* exec_;
    MuxSession::Options session_options_;
    std::shared_ptr<MuxOwnership> ownership_;
    std::shared_ptr<MuxForwardRegistry> forward_registry_;
    std::vector<EventLoop*> loops_;
    std::mutex mutex_;
    std::function<void(std::size_t)> on_listener_closed_;
    std::map<std::uint64_t, std::shared_ptr<MuxConnection>> active_;
    std::map<std::uint64_t, std::size_t> listener_connections_;
    std::map<std::uint64_t, ReverseCallbacks> reverse_callbacks_;
    struct OwnerConnection {
        OwnerConnection() : owner(), connection_id(0U), deadline_ms(0U) {}
        std::shared_ptr<MuxBrokerOwner> owner;
        std::shared_ptr<MuxConnectionLease> lease;
        std::uint64_t connection_id;
        std::uint64_t deadline_ms;
        EventLoop::Timer timer;
    };
    void expire_owner(
        const std::string& principal,
        const std::shared_ptr<MuxBrokerOwner>& owner,
        std::uint64_t now_ms,
        const EventLoop::TimerKey& fired = EventLoop::TimerKey()
    );
    void evict_owner(const std::shared_ptr<MuxBrokerOwner>& owner);
    std::map<std::string, OwnerConnection> current_;
};

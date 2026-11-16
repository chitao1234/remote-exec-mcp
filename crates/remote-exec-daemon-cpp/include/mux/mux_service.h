#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mux/mux_session.h"
#include "platform/basic_mutex.h"

class BlockingPool;
class EventLoop;
class ExecService;
class MuxConnection;
class Stream;

// Owns listener-side yamux connections and the per-broker current connection.
// A new Hello for the same broker_id closes the previous connection.
class MuxService {
public:
    MuxService(
        const DaemonConfig& config,
        const AppMetadata& metadata,
        ExecService* exec,
        BlockingPool* pool,
        const std::vector<EventLoop*>& loops,
        const std::function<void(std::size_t)>& on_listener_closed,
        std::shared_ptr<TranscriptStore> transcript_store = std::shared_ptr<TranscriptStore>(),
        const MuxRpc* mux_rpc = nullptr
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

    // Adopt one reverse-mode mux connection on shard 0 and invoke the callback
    // when it closes.
    void adopt_reverse(
        std::uint64_t id,
        const std::shared_ptr<Stream>& stream,
        const std::function<void(bool)>& on_closed
    );
    void close_all();

    // Connection callbacks.
    void on_hello(std::uint64_t id, const std::string& broker_id);
    void on_closed(std::uint64_t id);

    MuxService(const MuxService&) = delete;
    MuxService& operator=(const MuxService&) = delete;

private:
    bool adopt_internal(
        std::uint64_t id,
        std::size_t shard,
        const std::shared_ptr<Stream>& stream,
        const std::string& initial_input,
        bool listener_connection
    );

    const std::size_t max_connections_;
    MuxSession::Options session_options_;
    std::shared_ptr<MuxOwnership> ownership_;
    std::shared_ptr<MuxForwardRegistry> forward_registry_;
    std::vector<EventLoop*> loops_;
    BasicMutex mutex_;
    std::function<void(std::size_t)> on_listener_closed_;
    std::map<std::uint64_t, std::shared_ptr<MuxConnection>> active_;
    std::map<std::uint64_t, std::size_t> listener_connections_;
    std::map<std::uint64_t, std::function<void(bool)>> reverse_closed_;
    std::map<std::string, std::uint64_t> current_;
};

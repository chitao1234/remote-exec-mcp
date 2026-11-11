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
class ReactorRouter;
class Stream;

// Owns listener-side yamux connections and the per-broker current connection.
// A new Hello for the same broker_id closes the previous connection.
class MuxService {
public:
    MuxService(
        const DaemonConfig& config,
        const AppMetadata& metadata,
        const ReactorRouter* router,
        ExecService* exec,
        BlockingPool* pool,
        const std::vector<EventLoop*>& loops
    );
    ~MuxService();

    // Called on the shard loop that owns the adopted stream.
    void adopt(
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
        const std::function<void()>& on_closed
    );
    void close_all();

    // Connection callbacks.
    void on_hello(std::uint64_t id, const std::string& broker_id);
    void on_closed(std::uint64_t id);

    MuxService(const MuxService&) = delete;
    MuxService& operator=(const MuxService&) = delete;

private:
    MuxSession::Options session_options_;
    std::vector<EventLoop*> loops_;
    BasicMutex mutex_;
    std::map<std::uint64_t, std::shared_ptr<MuxConnection>> active_;
    std::map<std::uint64_t, std::function<void()>> reverse_closed_;
    std::map<std::string, std::uint64_t> current_;
};

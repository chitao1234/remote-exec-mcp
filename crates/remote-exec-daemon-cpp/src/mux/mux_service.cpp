#include "mux/mux_service.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/stream.h"
#include "mux/mux_connection.h"

MuxService::MuxService(
    const DaemonConfig& config,
    const AppMetadata& metadata,
    const ReactorRouter* router,
    ExecService* exec,
    BlockingPool* pool,
    const std::vector<EventLoop*>& loops
)
    : session_options_(), loops_(loops), mutex_(), active_(), current_() {
    session_options_.config = &config;
    session_options_.metadata = &metadata;
    session_options_.router = router;
    session_options_.exec = exec;
    session_options_.pool = pool;
}

MuxService::~MuxService() {
    close_all();
}

void MuxService::adopt(
    std::uint64_t id,
    std::size_t shard,
    const std::shared_ptr<Stream>& stream,
    const std::string& initial_input
) {
    if (!stream || shard >= loops_.size() || loops_[shard] == nullptr) {
        if (stream) {
            stream->close();
        }
        return;
    }

    std::shared_ptr<MuxConnection> connection(
        new MuxConnection(id, shard, stream, loops_[shard], this, session_options_)
    );

    std::shared_ptr<MuxConnection> previous;
    {
        BasicLockGuard lock(mutex_);
        const std::map<std::uint64_t, std::shared_ptr<MuxConnection>>::iterator it =
            active_.find(id);
        if (it != active_.end()) {
            previous = it->second;
        }
        active_[id] = connection;
    }
    if (previous) {
        previous->request_close();
    }

    connection->start(initial_input);
}

void MuxService::adopt_reverse(
    std::uint64_t id,
    const std::shared_ptr<Stream>& stream,
    const std::function<void()>& on_closed
) {
    if (!stream) {
        if (on_closed) {
            on_closed();
        }
        return;
    }
    {
        BasicLockGuard lock(mutex_);
        reverse_closed_[id] = on_closed;
    }
    adopt(id, 0U, stream, std::string());
}

void MuxService::close_all() {
    std::vector<std::shared_ptr<MuxConnection>> connections;
    {
        BasicLockGuard lock(mutex_);
        connections.reserve(active_.size());
        for (std::map<std::uint64_t, std::shared_ptr<MuxConnection>>::const_iterator it =
                 active_.begin();
             it != active_.end();
             ++it) {
            connections.push_back(it->second);
        }
        active_.clear();
        reverse_closed_.clear();
        current_.clear();
    }
    for (std::size_t i = 0; i < connections.size(); ++i) {
        connections[i]->close();
    }
}

void MuxService::on_hello(std::uint64_t id, const std::string& broker_id) {
    std::shared_ptr<MuxConnection> previous;
    {
        BasicLockGuard lock(mutex_);
        const std::map<std::string, std::uint64_t>::iterator current = current_.find(broker_id);
        if (current != current_.end() && current->second != id) {
            const std::map<std::uint64_t, std::shared_ptr<MuxConnection>>::iterator it =
                active_.find(current->second);
            if (it != active_.end()) {
                previous = it->second;
            }
        }
        current_[broker_id] = id;
    }
    if (previous) {
        previous->request_close();
    }
}

void MuxService::on_closed(std::uint64_t id) {
    std::function<void()> reverse_closed;
    {
        BasicLockGuard lock(mutex_);
        const std::map<std::uint64_t, std::shared_ptr<MuxConnection>>::iterator it =
            active_.find(id);
        if (it != active_.end()) {
            active_.erase(it);
        }
        const std::map<std::uint64_t, std::function<void()>>::iterator reverse =
            reverse_closed_.find(id);
        if (reverse != reverse_closed_.end()) {
            reverse_closed = reverse->second;
            reverse_closed_.erase(reverse);
        }
        std::map<std::string, std::uint64_t>::iterator current = current_.begin();
        while (current != current_.end()) {
            if (current->second == id) {
                current_.erase(current++);
            } else {
                ++current;
            }
        }
    }
    if (reverse_closed) {
        reverse_closed();
    }
}

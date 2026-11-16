#include "mux/mux_service.h"

#include "core/logging.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/stream.h"
#include "mux/mux_connection.h"
#include "mux/mux_forward.h"

MuxService::MuxService(
    const DaemonConfig& config,
    const AppMetadata& metadata,
    ExecService* exec,
    BlockingPool* pool,
    const std::vector<EventLoop*>& loops,
    const std::function<void(std::size_t)>& on_listener_closed,
    std::shared_ptr<TranscriptStore> transcript_store,
    const MuxRpc* mux_rpc
)
    : max_connections_(config.max_connections), session_options_(),
      ownership_(new MuxOwnership(
          config.max_sessions_per_broker,
          config.max_forward_streams_per_broker,
          static_cast<std::uint64_t>(config.max_transcript_bytes_per_broker)
      )),
      forward_registry_(), loops_(loops), mutex_(), on_listener_closed_(on_listener_closed),
      active_(), listener_connections_(), reverse_closed_(), current_() {
    forward_registry_.reset(
        new MuxForwardRegistry(ownership_, loops_.empty() ? nullptr : loops_[0], 10000U)
    );
    forward_registry_->set_self(std::weak_ptr<MuxForwardRegistry>(forward_registry_));
    session_options_.config = &config;
    session_options_.metadata = &metadata;
    session_options_.ownership = ownership_;
    session_options_.forward_registry = forward_registry_;
    session_options_.allowed_brokers = config.allowed_brokers;
    session_options_.mux_rpc = mux_rpc;
    session_options_.exec = exec;
    session_options_.transcript_store = transcript_store;
    session_options_.pool = pool;
}

MuxService::~MuxService() {
    close_all();
}

bool MuxService::adopt(
    std::uint64_t id,
    std::size_t shard,
    const std::shared_ptr<Stream>& stream,
    const std::string& initial_input
) {
    return adopt_internal(id, shard, stream, initial_input, true);
}

bool MuxService::adopt_internal(
    std::uint64_t id,
    std::size_t shard,
    const std::shared_ptr<Stream>& stream,
    const std::string& initial_input,
    bool listener_connection
) {
    if (!stream || shard >= loops_.size() || loops_[shard] == nullptr) {
        return false;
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
        } else if (active_.size() >= max_connections_) {
            return false;
        }
        active_[id] = connection;
        if (listener_connection) {
            listener_connections_[id] = shard;
        }
    }
    if (previous) {
        previous->request_close();
    }

    connection->start(initial_input);
    return true;
}

void MuxService::adopt_reverse(
    std::uint64_t id,
    const std::shared_ptr<Stream>& stream,
    const std::function<void(bool)>& on_closed
) {
    if (!stream) {
        if (on_closed) {
            on_closed(false);
        }
        return;
    }
    {
        BasicLockGuard lock(mutex_);
        reverse_closed_[id] = on_closed;
    }
    if (!adopt_internal(id, 0U, stream, std::string(), false)) {
        stream->close();
        this->on_closed(id);
    }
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
        listener_connections_.clear();
        reverse_closed_.clear();
        current_.clear();
    }
    for (std::size_t i = 0; i < connections.size(); ++i) {
        connections[i]->close();
    }
    if (forward_registry_) {
        forward_registry_->shutdown();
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
        log_message(
            LOG_ERROR,
            "mux",
            "broker id `" + broker_id
                + "` opened a new connection while its previous connection was active; "
                  "fencing the previous connection (same-broker-id contention)"
        );
        previous->request_close();
    }
}

void MuxService::on_closed(std::uint64_t id) {
    std::function<void(bool)> reverse_closed;
    bool reverse_hello_complete = false;
    bool listener_closed = false;
    std::size_t listener_shard = 0U;
    {
        BasicLockGuard lock(mutex_);
        const std::map<std::uint64_t, std::shared_ptr<MuxConnection>>::iterator it =
            active_.find(id);
        if (it != active_.end()) {
            reverse_hello_complete = it->second->hello_complete();
            active_.erase(it);
        }
        const std::map<std::uint64_t, std::size_t>::iterator listener =
            listener_connections_.find(id);
        if (listener != listener_connections_.end()) {
            listener_closed = true;
            listener_shard = listener->second;
            listener_connections_.erase(listener);
        }
        const std::map<std::uint64_t, std::function<void(bool)>>::iterator reverse =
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
    if (listener_closed && on_listener_closed_) {
        on_listener_closed_(listener_shard);
    }
    if (reverse_closed) {
        reverse_closed(reverse_hello_complete);
    }
}

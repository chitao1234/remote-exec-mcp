#include "mux/mux_service.h"
#include <mutex>

#include "core/event_loop.h"
#include "core/exception_message.h"
#include "core/logging.h"
#include "exec/exec_service.h"
#include "platform/platform.h"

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
    const MuxRpc* mux_rpc
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    ,
    std::shared_ptr<TranscriptStore> transcript_store
#endif
)
    : max_connections_(config.max_connections),
      broker_disconnect_ttl_ms_(
          static_cast<std::uint64_t>(config.broker_disconnect_ttl_seconds) * 1000U
      ),
      exec_(exec), session_options_(),
      ownership_(new MuxOwnership(config.max_forward_streams_per_broker)), forward_registry_(),
      loops_(loops), mutex_(), on_listener_closed_(on_listener_closed), active_(),
      listener_connections_(), reverse_callbacks_(), current_() {
    forward_registry_.reset(new MuxForwardRegistry(
        ownership_,
        loops_.empty() ? nullptr : loops_[0],
        broker_disconnect_ttl_ms_
    ));
    forward_registry_->set_self(std::weak_ptr<MuxForwardRegistry>(forward_registry_));
    session_options_.config = &config;
    session_options_.metadata = &metadata;
    session_options_.ownership = ownership_;
    session_options_.forward_registry = forward_registry_;
    session_options_.allowed_brokers = config.allowed_brokers;
    session_options_.mux_rpc = mux_rpc;
    session_options_.exec = exec;
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    session_options_.transcript_store = transcript_store;
#endif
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
        std::lock_guard<std::mutex> lock(mutex_);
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
    const std::function<void(bool, const std::string&)>& on_closed,
    const std::function<void()>& on_activated
) {
    if (!stream) {
        if (on_closed) {
            on_closed(false, "reverse connection has no stream");
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reverse_callbacks_[id] = ReverseCallbacks{on_closed, on_activated};
    }
    if (!adopt_internal(id, 0U, stream, std::string(), false)) {
        stream->close();
        this->on_closed(id, "failed to adopt reverse mux connection");
    }
}

void MuxService::close_shard(std::size_t shard) {
    std::vector<std::shared_ptr<MuxConnection>> connections;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : active_)
            if (entry.second->shard_index() == shard)
                connections.push_back(entry.second);
    }
    for (const auto& connection : connections)
        connection->close();
}

void MuxService::close_all() {
    std::vector<std::shared_ptr<MuxConnection>> connections;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connections.reserve(active_.size());
        for (std::map<std::uint64_t, std::shared_ptr<MuxConnection>>::const_iterator it =
                 active_.begin();
             it != active_.end();
             ++it) {
            connections.push_back(it->second);
        }
        active_.clear();
        listener_connections_.clear();
        reverse_callbacks_.clear();
        for (auto& entry : current_) {
            ownership_->expire_owner(entry.second.owner);
            if (entry.second.lease)
                entry.second.lease->valid.store(false);
            if (entry.second.timer && !loops_.empty()) {
                loops_[0]->cancel_timer(entry.second.timer);
            }
        }
        current_.clear();
    }
    for (std::size_t i = 0; i < connections.size(); ++i) {
        connections[i]->close();
    }
    if (forward_registry_) {
        forward_registry_->shutdown();
    }
}

std::shared_ptr<MuxConnectionLease> MuxService::observe(const std::string& principal) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = current_.find(principal);
    return found == current_.end() ? std::shared_ptr<MuxConnectionLease>() : found->second.lease;
}
std::shared_ptr<MuxConnectionLease> MuxService::activate(
    std::uint64_t id,
    const std::string& principal,
    const std::shared_ptr<MuxConnectionLease>& observed
) {
    std::shared_ptr<MuxConnection> previous;
    std::shared_ptr<MuxBrokerOwner> expired;
    std::shared_ptr<MuxConnectionLease> installed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto admitted = active_.find(id);
        if (admitted == active_.end())
            return {};
        const auto found = current_.find(principal);
        const auto current_lease =
            found == current_.end() ? std::shared_ptr<MuxConnectionLease>() : found->second.lease;
        // Hello only observed identity. A candidate never renews retention and
        // cannot overwrite a different candidate which committed since then.
        if (current_lease != observed)
            return {};
        const auto now = platform::monotonic_ms();
        if (found != current_.end() && found->second.deadline_ms
            && found->second.deadline_ms <= now) {
            expired = found->second.owner;
        }

        // Construct both objects before changing the current connection. Owner
        // construction can throw while generating its token.
        const auto owner = found == current_.end() || expired
                               ? std::make_shared<MuxBrokerOwner>(principal)
                               : found->second.owner;
        installed = std::make_shared<MuxConnectionLease>(id, owner);
        auto& current = found == current_.end() ? current_[principal] : found->second;
        if (expired)
            ownership_->expire_owner(expired);
        if (current.timer && !loops_.empty())
            loops_[0]->cancel_timer(current.timer);
        if (current.lease)
            current.lease->valid.store(false);
        if (current.connection_id && current.connection_id != id) {
            const auto old = active_.find(current.connection_id);
            if (old != active_.end())
                previous = old->second;
        }
        current.owner = owner;
        current.lease = installed;
        current.connection_id = id;
        current.deadline_ms = 0U;
    }
    if (expired)
        evict_owner(expired);
    if (previous)
        previous->request_close();
    return installed;
}

void MuxService::expire_owner(
    const std::string& principal,
    const std::shared_ptr<MuxBrokerOwner>& owner,
    std::uint64_t now_ms,
    const EventLoop::TimerKey& fired
) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = current_.find(principal);
        if (found == current_.end() || found->second.owner != owner
            || found->second.connection_id != 0U || found->second.deadline_ms == 0U
            || now_ms < found->second.deadline_ms) {
            return;
        }
        if (fired.id && !found->second.timer.consume(fired))
            return;
        ownership_->expire_owner(owner);
        if (found->second.timer && !loops_.empty()) {
            loops_[0]->cancel_timer(found->second.timer);
        }
        current_.erase(found);
    }
    evict_owner(owner);
}

#ifdef REMOTE_EXEC_CPP_TESTING
void MuxService::expire_detached_forwards_for_testing(std::uint64_t now_ms) {
    forward_registry_->expire_detached_for_testing(now_ms);
}
void MuxService::expire_owners_for_testing(std::uint64_t now_ms) {
    std::vector<std::pair<std::string, std::shared_ptr<MuxBrokerOwner>>> candidates;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : current_) {
            if (entry.second.connection_id == 0U) {
                candidates.push_back(std::make_pair(entry.first, entry.second.owner));
            }
        }
    }
    for (const auto& entry : candidates) {
        expire_owner(entry.first, entry.second, now_ms);
    }
}
#endif

void MuxService::evict_owner(const std::shared_ptr<MuxBrokerOwner>& owner) {
    REMOTE_EXEC_CPP_LOG(
        LOG_INFO,
        "mux",
        "disconnected broker retention expired; evicting resources for `" + owner->principal + "`"
    );
    if (forward_registry_) {
        forward_registry_->evict_owner(owner->token, std::function<void()>());
    }
    if (exec_) {
        exec_->evict_owner_async(owner, std::function<void()>());
    }
}

void MuxService::on_closed(std::uint64_t id, const std::string& failure) {
    std::function<void(bool, const std::string&)> reverse_closed;
    bool reverse_hello_complete = false;
    bool listener_closed = false;
    std::size_t listener_shard = 0U;
    {
        std::lock_guard<std::mutex> lock(mutex_);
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
        const auto reverse = reverse_callbacks_.find(id);
        if (reverse != reverse_callbacks_.end()) {
            reverse_closed = reverse->second.closed;
            reverse_callbacks_.erase(reverse);
        }
        for (auto& entry : current_) {
            auto& current = entry.second;
            if (current.connection_id != id) {
                continue;
            }
            if (current.lease)
                current.lease->valid.store(false);
            current.connection_id = 0U;
            current.deadline_ms = platform::monotonic_ms() + broker_disconnect_ttl_ms_;
            if (!loops_.empty()) {
                const auto principal = entry.first;
                const auto owner = current.owner;
                current.timer = loops_[0]->add_timer(
                    current.deadline_ms,
                    [this, principal, owner](const EventLoop::TimerKey& fired) {
                        expire_owner(principal, owner, platform::monotonic_ms(), fired);
                    }
                );
            }
        }
    }
    if (listener_closed && on_listener_closed_) {
        on_listener_closed_(listener_shard);
    }
    if (reverse_closed) {
        reverse_closed(reverse_hello_complete, failure);
    } else if (!failure.empty()) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "mux",
            LogMessageBuilder("mux connection failed")
                .field("connection_id", id)
                .field("shard", listener_shard)
                .quoted_field("reason", failure)
                .str()
        );
    }
}

void MuxService::on_activated(std::uint64_t id) {
    std::function<void()> activated;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = reverse_callbacks_.find(id);
        if (found != reverse_callbacks_.end())
            activated = std::move(found->second.activated);
    }
    if (activated) {
        // The lease is installed and Activated is transport-owned. This
        // observation must not turn that committed connection into a failure.
        try {
            activated();
        } catch (...) {
            REMOTE_EXEC_CPP_LOG(
                LOG_ERROR,
                "mux",
                LogMessageBuilder("connection activation notification failed")
                    .field("connection_id", id)
                    .quoted_field("reason", exception_message(std::current_exception()))
                    .str()
            );
        }
    }
}

#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
std::function<void()> MuxService::transcript_maintenance() const {
    const auto store = session_options_.transcript_store;
    return [store]() {
        if (!store)
            return;
        std::string error;
        (void)store->maintain(&error); // The store owns suppressed maintenance diagnostics.
    };
}
#endif

#include "mux/mux_service.h"

#include "core/event_loop.h"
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
    std::shared_ptr<TranscriptStore> transcript_store,
    const MuxRpc* mux_rpc
)
    : max_connections_(config.max_connections),
      broker_disconnect_ttl_ms_(
          static_cast<std::uint64_t>(config.broker_disconnect_ttl_seconds) * 1000U
      ),
      exec_(exec), session_options_(),
      ownership_(new MuxOwnership(
          config.max_forward_streams_per_broker,
          static_cast<std::uint64_t>(config.max_transcript_bytes_per_broker)
      )),
      forward_registry_(), loops_(loops), mutex_(), on_listener_closed_(on_listener_closed),
      active_(), listener_connections_(), reverse_closed_(), current_() {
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
    session_options_.transcript_store = transcript_store;
    session_options_.pool = pool;
    if (exec_) {
        const auto ownership = ownership_;
        exec_->set_retired_callback([ownership](const std::string& id) {
            ownership->release_session(id);
        });
    }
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

void MuxService::close_shard(std::size_t shard) {
    std::vector<std::shared_ptr<MuxConnection>> connections;
    {
        BasicLockGuard lock(mutex_);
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
        for (const auto& entry : current_) {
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
    BasicLockGuard lock(mutex_);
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
        BasicLockGuard lock(mutex_);
        const auto admitted = active_.find(id);
        if (admitted == active_.end())
            return {};
        auto found = current_.find(principal);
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
            ownership_->expire_owner(expired);
            if (found->second.timer && !loops_.empty())
                loops_[0]->cancel_timer(found->second.timer);
            current_.erase(found);
        }
        auto& current = current_[principal];
        if (!current.owner)
            current.owner = std::make_shared<MuxBrokerOwner>(principal);
        if (current.timer && !loops_.empty())
            loops_[0]->cancel_timer(current.timer);
        if (current.lease)
            current.lease->valid.store(false);
        if (current.connection_id && current.connection_id != id) {
            const auto old = active_.find(current.connection_id);
            if (old != active_.end())
                previous = old->second;
        }
        installed = std::make_shared<MuxConnectionLease>(id, current.owner);
        current.lease = installed;
        current.connection_id = id;
        current.deadline_ms = 0U;
        current.timer = 0U;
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
    std::uint64_t now_ms
) {
    {
        BasicLockGuard lock(mutex_);
        const auto found = current_.find(principal);
        if (found == current_.end() || found->second.owner != owner
            || found->second.connection_id != 0U || found->second.deadline_ms == 0U
            || now_ms < found->second.deadline_ms) {
            return;
        }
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
        BasicLockGuard lock(mutex_);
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
    log_message(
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
                current.timer =
                    loops_[0]->add_timer(current.deadline_ms, [this, principal, owner]() {
                        expire_owner(principal, owner, platform::monotonic_ms());
                    });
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

std::function<void()> MuxService::transcript_maintenance() const {
    const auto store = session_options_.transcript_store;
    const auto ownership = ownership_;
    return [store, ownership]() {
        if (!store)
            return;
        std::string error;
        if (!store->maintain(
                [ownership](const std::vector<TranscriptRotation>& rotations) {
                    // Called under the selected archive's lock, so a replacement
                    // claim cannot overtake cleanup accounting for the same ID.
                    for (const auto& rotation : rotations) {
                        const auto token = ownership->transcript_token(rotation.session_id);
                        if (rotation.removed)
                            ownership->release_transcript(rotation.session_id, token);
                        else
                            ownership->subtract_transcript_bytes_for_session(
                                rotation.session_id,
                                rotation.freed_bytes,
                                token
                            );
                    }
                },
                &error
            ))
            log_message(LOG_WARN, "transcript", error);
    };
}

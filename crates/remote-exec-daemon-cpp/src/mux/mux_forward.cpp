#include "mux/mux_forward.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/exception_message.h"
#include "core/logging.h"
#include "core/reconnect_diagnostics.h"
#include "core/stream.h"
#include "generated/contract.h"
#include "mux/envelope.h"
#include "mux/mux_session_io.h"
#include "mux/pending_send.h"
#include "platform/platform.h"
#include "platform/socket.h"
#include "port_forward/port_forward_endpoint.h"
#include "port_forward/port_forward_error.h"
#include "port_forward/port_forward_socket_ops.h"
#include "rpc/rpc_failures.h"

namespace {

using remote_exec::contract::MessageKind;
using remote_exec::wire::ForwardDial;
using remote_exec::wire::ForwardProtocol;
using remote_exec::wire::ForwardRegister;
using remote_exec::wire::ForwardRole;

const std::size_t FORWARD_READ_CHUNK = 64U * 1024U;
const std::size_t FORWARD_UDP_BUFFER = 64U * 1024U;
const int FORWARD_ACCEPTS_PER_EVENT = 32;

std::string forward_error_message(
    const std::string& operation,
    const std::string& endpoint,
    const std::string& detail
) {
    std::string message = operation + " on `" + endpoint + "` failed";
    if (!detail.empty()) {
        message += ": " + detail;
    }
    return message;
}

} // namespace

class ForwardQuota {
public:
    ForwardQuota(const std::shared_ptr<MuxOwnership>& ownership, const std::string& broker)
        : ownership_(ownership), broker_(broker) {}
    ~ForwardQuota() {
        if (ownership_)
            ownership_->release_forward(broker_);
    }

private:
    std::shared_ptr<MuxOwnership> ownership_;
    std::string broker_;
};
struct ForwardPreparation;
struct ForwardTcpRelay;
struct ForwardUdpRelay;
struct MuxForwardRole {
    MuxForwardRole()
        : role(ForwardRole::Listen), protocol(ForwardProtocol::Tcp), max_streams(1U),
          max_forward_queued_bytes(0U), max_udp_peers(0U), next_stream_seq(1U),
          phase(Phase::Preparing), workers(0U), detached_at_ms(0U) {}

    std::string forward_id;
    ForwardRole role;
    ForwardProtocol protocol;
    std::string connect_endpoint;
    std::string bound_endpoint;
    unsigned long max_streams;
    std::uint64_t max_forward_queued_bytes;
    unsigned long max_udp_peers;
    UniqueSocket listener;
    UniqueSocket udp_socket;
    std::uint64_t next_stream_seq;
    enum class Phase { Preparing, Attached, Detaching, Detached, Removing, Closed };
    enum class Retirement { Detach, Remove };
    std::atomic<Phase> phase;
    std::size_t workers;
    std::uint64_t detached_at_ms;
    std::string broker_id;
    std::string listen_endpoint;
    std::unique_ptr<ForwardQuota> quota;
    std::shared_ptr<ForwardPreparation> preparation;
    std::map<std::uint32_t, std::shared_ptr<ForwardTcpRelay>> tcp;
    std::map<std::uint32_t, std::shared_ptr<ForwardUdpRelay>> udp;
    std::vector<std::function<void()>> retired;
    std::function<void(const std::function<void()>&)> remove;
    ReconnectDiagnostics connect_diagnostics;

    bool matches(const ForwardRegister& registration) const {
        // The broker replaces an ephemeral listen request with our bound
        // endpoint after ACK. Both identify this same listener on recovery.
        // The connect role owns no listener, so that field is only metadata.
        return protocol == registration.protocol
               && connect_endpoint == registration.connect_endpoint
               && (role == ForwardRole::Connect || listen_endpoint == registration.listen_endpoint
                   || (!bound_endpoint.empty() && bound_endpoint == registration.listen_endpoint));
    }
};

struct ForwardStreamOwner {
    virtual ~ForwardStreamOwner() {}
    virtual std::shared_ptr<MuxForwardRole> role_owner() const = 0;
    std::deque<PendingSend> pending_send;
};

struct ForwardTcpRelay : ForwardStreamOwner {
    ForwardTcpRelay()
        : stream_id(0U), socket_read_eof(false), mux_eof(false), send_shutdown(false),
          closed(false) {}

    std::shared_ptr<MuxForwardRole> entry;
    std::shared_ptr<MuxForwardRole> role_owner() const override { return entry; }
    std::uint32_t stream_id;
    std::shared_ptr<Stream> socket;
    OwnedBytes to_socket;
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    bool socket_read_eof;
    bool mux_eof;
    bool send_shutdown;
    bool closed;
    std::uint64_t send_shutdown_deadline = 0U;
    EventLoop::Timer send_shutdown_retry;
};

struct ForwardUdpPeer {
    std::uint64_t last_used;
    UniqueSocket socket;
};

struct ForwardUdpRelay : ForwardStreamOwner {
    ForwardUdpRelay() : stream_id(0U), closed(false), pending_length(0U), pending_bytes(0U) {}

    std::shared_ptr<MuxForwardRole> entry;
    std::shared_ptr<MuxForwardRole> role_owner() const override { return entry; }
    std::uint32_t stream_id;
    SocketAddress destination;
    bool closed;
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    std::size_t pending_input_bytes = 0U;
    std::string pending_peer;
    std::uint32_t pending_length;
    std::deque<std::pair<std::string, OwnedBytes>> pending_datagrams;
    std::size_t pending_bytes;
    std::map<std::string, std::shared_ptr<ForwardUdpPeer>> peers;
    ReconnectDiagnostics io_diagnostics;
};

struct ForwardPreparation {
    explicit ForwardPreparation(const ForwardRegister& value) : registration(value) {}
    ForwardRegister registration;
    std::string error;
    std::string error_code;
    remote_exec::wire::Optional<remote_exec::wire::SystemContext> error_system;
    std::vector<MuxForwardManager::RegisterDone> callbacks;
    UniqueSocket listener;
    UniqueSocket udp_socket;
    std::string bound_endpoint;
};

namespace {
void report_forward_failure(
    const std::shared_ptr<MuxForwardRole>& role,
    ReconnectDiagnostics& diagnostics,
    std::uint32_t stream_id,
    const char* operation,
    const std::string& reason
) {
    const auto level =
        diagnostics.failed(platform::monotonic_ms(), std::string(operation) + ": " + reason, false);
    if (!log_enabled(level))
        return;
    log_message(
        level,
        "forward",
        LogMessageBuilder("forward connection operation failed")
            .quoted_field("forward_id", role->forward_id)
            .quoted_field("broker_id", role->broker_id)
            .field("stream_id", stream_id)
            .quoted_field("endpoint", role->connect_endpoint)
            .quoted_field("operation", operation)
            .quoted_field("reason", reason)
            .str()
    );
}

void report_connect_recovery(const std::shared_ptr<MuxForwardRole>& role) {
    const auto recovery = role->connect_diagnostics.activated(platform::monotonic_ms());
    if (recovery.recovered)
        log_message(
            LOG_INFO,
            "forward",
            LogMessageBuilder("forward destination operation recovered")
                .quoted_field("forward_id", role->forward_id)
                .quoted_field("endpoint", role->connect_endpoint)
                .field("duration_ms", recovery.duration_ms)
                .field("suppressed", recovery.suppressed)
                .str()
        );
}
} // namespace
MuxForwardRegistry::MuxForwardRegistry(
    const std::shared_ptr<MuxOwnership>& ownership,
    EventLoop* loop,
    std::uint64_t detached_retention_ms
)
    : ownership_(ownership), loop_(loop), detached_retention_ms_(detached_retention_ms),
      stopping_(false) {
}
MuxForwardRegistry::~MuxForwardRegistry() {
    shutdown();
}
void MuxForwardRegistry::set_self(const std::weak_ptr<MuxForwardRegistry>& self) {
    self_ = self;
    request_sweep();
}
void MuxForwardRegistry::request_sweep() {
    // Registry changes can originate on any connection shard. Only the
    // registry loop recomputes and replaces its one expiry registration.
    const auto self = self_;
    if (loop_)
        loop_->post([self]() {
            if (const auto registry = self.lock())
                registry->schedule_sweep();
        });
}
std::shared_ptr<MuxForwardRole> MuxForwardRegistry::acquire(
    const std::string& broker,
    const ForwardRegister& registration,
    std::string* error,
    bool* quota_exhausted,
    const std::function<void(const std::shared_ptr<MuxForwardRole>&, const std::function<void()>&)>&
        remove
) {
    BasicLockGuard lock(mutex_);
    const Key key(broker, registration.forward_id, registration.role == ForwardRole::Connect);
    const auto found = entries_.find(key);
    if (found != entries_.end()) {
        const auto role = found->second;
        if (role->phase != MuxForwardRole::Phase::Detached) {
            *error = "forward role is still attached or retiring";
            return {};
        }
        if (!role->matches(registration)) {
            *error = "forward role is already registered with different settings";
            return {};
        }
        const std::weak_ptr<MuxForwardRole> weak = role;
        role->remove = [weak, remove](const std::function<void()>& done) {
            if (const auto held = weak.lock())
                remove(held, done);
            else
                done();
        };
        role->listen_endpoint = registration.listen_endpoint;
        role->phase = MuxForwardRole::Phase::Preparing;
        request_sweep();
        return role;
    }
    if (stopping_) {
        *error = "forward registry is stopping";
        return {};
    }
    if (ownership_ && !ownership_->reserve_forward(broker, error)) {
        *quota_exhausted = true;
        return {};
    }
    const auto role = std::make_shared<MuxForwardRole>();
    role->broker_id = broker;
    role->forward_id = registration.forward_id;
    role->role = registration.role;
    role->protocol = registration.protocol;
    role->connect_endpoint = registration.connect_endpoint;
    role->listen_endpoint = registration.listen_endpoint;
    role->quota.reset(new ForwardQuota(ownership_, broker));
    const std::weak_ptr<MuxForwardRole> weak = role;
    role->remove = [weak, remove](const std::function<void()>& done) {
        if (const auto held = weak.lock())
            remove(held, done);
        else
            done();
    };
    entries_[key] = role;
    return role;
}
void MuxForwardRegistry::detached(const std::shared_ptr<MuxForwardRole>& role) {
    BasicLockGuard lock(mutex_);
    if (role->phase == MuxForwardRole::Phase::Removing) {
        const Key key(role->broker_id, role->forward_id, role->role == ForwardRole::Connect);
        entries_.erase(key);
        role->listener.reset();
        role->udp_socket.reset();
        role->quota.reset();
        role->phase = MuxForwardRole::Phase::Closed;
    } else {
        role->detached_at_ms = platform::monotonic_ms();
        role->phase = MuxForwardRole::Phase::Detached;
    }
    request_sweep();
}
void MuxForwardRegistry::erase(const std::shared_ptr<MuxForwardRole>& role) {
    BasicLockGuard lock(mutex_);
    const Key key(role->broker_id, role->forward_id, role->role == ForwardRole::Connect);
    const auto it = entries_.find(key);
    if (it != entries_.end() && it->second == role)
        entries_.erase(it);
    role->phase = MuxForwardRole::Phase::Closed;
    role->listener.reset();
    role->udp_socket.reset();
    role->quota.reset();
    request_sweep();
}
void MuxForwardRegistry::remove(
    const std::string& broker,
    const std::string& id,
    const std::function<void()>& done
) {
    std::vector<std::function<void(const std::function<void()>&)>> removers;
    {
        BasicLockGuard lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            const auto role = it->second;
            if (role->broker_id != broker || role->forward_id != id) {
                ++it;
                continue;
            }
            if (role->phase == MuxForwardRole::Phase::Detached) {
                role->phase = MuxForwardRole::Phase::Closed;
                role->listener.reset();
                role->udp_socket.reset();
                role->quota.reset();
                it = entries_.erase(it);
            } else {
                role->phase = MuxForwardRole::Phase::Removing;
                removers.push_back(role->remove);
                ++it;
            }
        }
        request_sweep();
    }
    if (removers.empty()) {
        done();
        return;
    }
    // Completion may arrive from different owner loops.
    const auto remaining = std::make_shared<std::atomic<std::size_t>>(removers.size());
    for (const auto& remove : removers)
        remove([remaining, done]() {
            if (remaining->fetch_sub(1U) == 1U)
                done();
        });
}
void MuxForwardRegistry::evict_owner(
    const std::string& owner_token,
    const std::function<void()>& done
) {
    std::vector<std::string> ids;
    {
        BasicLockGuard lock(mutex_);
        for (const auto& entry : entries_) {
            if (entry.second->broker_id == owner_token) {
                ids.push_back(entry.second->forward_id);
            }
        }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    if (ids.empty()) {
        if (done) {
            done();
        }
        return;
    }
    const auto remaining = std::make_shared<std::atomic<std::size_t>>(ids.size());
    for (const auto& id : ids) {
        remove(owner_token, id, [remaining, done]() {
            if (remaining->fetch_sub(1U) == 1U && done) {
                done();
            }
        });
    }
}

void MuxForwardRegistry::shutdown() {
    BasicLockGuard lock(mutex_);
    stopping_ = true;
    if (loop_ && sweep_timer_)
        loop_->cancel_timer(sweep_timer_);
    for (const auto& entry : entries_) {
        const auto& role = entry.second;
        if (role->workers == 0U) {
            role->listener.reset();
            role->udp_socket.reset();
            role->quota.reset();
        }
    }
    entries_.clear();
}
void MuxForwardRegistry::schedule_sweep() {
    if (!loop_)
        return;
    BasicLockGuard lock(mutex_);
    if (stopping_)
        return;
    sweep_timer_.cancel();
    std::uint64_t deadline = std::numeric_limits<std::uint64_t>::max();
    bool found = false;
    for (const auto& item : entries_) {
        const auto& role = item.second;
        if (role->phase != MuxForwardRole::Phase::Detached)
            continue;
        const auto remaining = std::numeric_limits<std::uint64_t>::max() - role->detached_at_ms;
        const auto expires = role->detached_at_ms + std::min(remaining, detached_retention_ms_);
        deadline = std::min(deadline, expires);
        found = true;
    }
    if (!found)
        return;
    const auto weak = self_;
    sweep_timer_ = loop_->add_timer(deadline, [weak](EventLoop::TimerKey fired) {
        if (const auto self = weak.lock())
            self->sweep_expired(fired);
    });
}
void MuxForwardRegistry::sweep_expired(EventLoop::TimerKey fired) {
    {
        BasicLockGuard lock(mutex_);
        if (!sweep_timer_.consume(fired))
            return;
        expire_detached_locked(platform::monotonic_ms());
    }
    schedule_sweep();
}
void MuxForwardRegistry::expire_detached_locked(std::uint64_t now_ms) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto role = it->second;
        if (role->phase == MuxForwardRole::Phase::Detached && now_ms >= role->detached_at_ms
            && now_ms - role->detached_at_ms >= detached_retention_ms_) {
            role->phase = MuxForwardRole::Phase::Closed;
            role->listener.reset();
            role->udp_socket.reset();
            role->quota.reset();
            it = entries_.erase(it);
        } else
            ++it;
    }
}
#ifdef REMOTE_EXEC_CPP_TESTING
void MuxForwardRegistry::expire_detached_for_testing(std::uint64_t now_ms) {
    BasicLockGuard lock(mutex_);
    expire_detached_locked(now_ms);
}
#endif

namespace {
remote_exec::wire::ForwardRegisterAck registration_ack(
    const ForwardRegister& registration,
    bool ok,
    const std::string& bound,
    const std::string& error,
    const std::string& code,
    bool quota,
    const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& system
) {
    remote_exec::wire::ForwardRegisterAck ack;
    ack.forward_id = registration.forward_id;
    if (ok) {
        if (!bound.empty()) {
            ack.listen_endpoint.has = true;
            ack.listen_endpoint.value = bound;
        }
        return ack;
    }
    const auto spec = rpc_error_spec(
        quota          ? "forward_limit_exceeded"
        : code.empty() ? "port_bind_failed"
                       : code.c_str()
    );
    const auto fallback = spec ? spec : rpc_error_spec("internal_error");
    ack.error.has = true;
    ack.error.value.kind = remote_exec::contract::error_kind_name(fallback->kind);
    ack.error.value.code = fallback->wire;
    ack.error.value.message = error.empty() ? "forward registration failed" : error;
    ack.error.value.retryable = fallback->retryable;
    ack.error.value.system = system;
    if (quota) {
        ack.error.value.quota.has = true;
        ack.error.value.quota.value.scope = "broker";
        ack.error.value.quota.value.resource = "forward_streams";
    }
    return ack;
}
} // namespace

struct MuxForwardManager::Impl : public std::enable_shared_from_this<MuxForwardManager::Impl> {
    typedef MuxForwardRole ForwardEntry;
    typedef ForwardTcpRelay TcpRelay;
    typedef ForwardUdpRelay UdpRelay;
    typedef ForwardUdpPeer UdpPeer;
    typedef ForwardPreparation PendingRegistration;

    explicit Impl(const Options& value);
    ~Impl();

    bool register_forward(
        const ForwardRegister& registration,
        std::string* error,
        std::string* endpoint,
        bool* quota_exhausted,
        std::string* error_code,
        remote_exec::wire::Optional<remote_exec::wire::SystemContext>* error_system,
        const std::shared_ptr<ForwardEntry>& prepared
    );
    void register_forward_async(const ForwardRegister& registration, const RegisterDone& done);
    void finish_registration(const std::shared_ptr<ForwardEntry>& role);
    void finish_retirement(const std::shared_ptr<ForwardEntry>& role);
    void retire_role(const std::shared_ptr<ForwardEntry>& role, ForwardEntry::Retirement reason);
    bool owns_stream(std::uint32_t stream_id) const;
    void cancel_registration(const std::string& forward_id, ForwardRole role);
    void remove_forward_async(const std::string& forward_id, const std::function<void()>& done);
    void remove_forward(const std::string& forward_id);
    void on_dial(
        std::uint32_t stream_id,
        const ForwardDial& dial,
        std::shared_ptr<remote_exec::mux::ReceiveInput> input
    );
    void on_stream_data(std::uint32_t stream_id, OwnedBytes data);
    void on_stream_closed(std::uint32_t stream_id);
    void on_stream_reset(std::uint32_t stream_id);
    void close();

    MuxSendResult flush_send(
        std::uint32_t stream_id,
        const std::shared_ptr<ForwardStreamOwner>& relay
    );
    MuxSendResult queue_send(
        std::uint32_t stream_id,
        const std::shared_ptr<ForwardStreamOwner>& relay,
        OwnedBytes bytes,
        bool finish
    );
    void on_stream_writable(std::uint32_t stream_id);
    void udp_update_interest(const std::shared_ptr<UdpRelay>& relay);
    MuxSendResult send_envelope(
        std::uint32_t stream_id,
        const std::shared_ptr<ForwardStreamOwner>& relay,
        mux_session_detail::EncodedMessage message,
        bool finish
    );
    MuxSendResult send_datagram(
        const std::shared_ptr<UdpRelay>& relay,
        const std::string& peer,
        std::vector<std::uint8_t> data
    );
    std::size_t queued_bytes(std::uint32_t stream_id) const;
    bool queued_within_limit(std::uint32_t stream_id, std::size_t extra) const;
    void reset_stream(std::uint32_t stream_id);

    void accept_ready(const std::shared_ptr<ForwardEntry>& entry);
    void tcp_events(std::uint32_t stream_id, const SocketReadyEvents& events);
    void tcp_socket_readable(const std::shared_ptr<TcpRelay>& relay);
    void tcp_mux_data(const std::shared_ptr<TcpRelay>& relay, OwnedBytes data);
    void tcp_pump_to_socket(const std::shared_ptr<TcpRelay>& relay);
    void tcp_update_interest(const std::shared_ptr<TcpRelay>& relay);
    void tcp_finish(const std::shared_ptr<TcpRelay>& relay);
    void tcp_send_fin(const std::shared_ptr<TcpRelay>& relay);
    void close_tcp_relay(const std::shared_ptr<TcpRelay>& relay, bool reset_mux);
    std::shared_ptr<TcpRelay> begin_tcp_connect(
        const std::shared_ptr<ForwardEntry>& entry,
        std::uint32_t stream_id
    );
    void finish_tcp_connect(
        const std::shared_ptr<TcpRelay>& relay,
        const std::shared_ptr<UniqueSocket>& socket,
        const std::exception_ptr& failure
    );

    bool register_tcp_listener(
        const std::shared_ptr<ForwardEntry>& entry,
        const std::string& endpoint,
        UniqueSocket reused_socket,
        const std::string& reused_endpoint,
        std::string* error,
        std::string* bound_endpoint,
        std::string* error_code,
        remote_exec::wire::Optional<remote_exec::wire::SystemContext>* error_system
    );
    bool register_udp_listener(
        const std::shared_ptr<ForwardEntry>& entry,
        const std::string& endpoint,
        UniqueSocket reused_socket,
        const std::string& reused_endpoint,
        std::string* error,
        std::string* bound_endpoint,
        std::string* error_code,
        remote_exec::wire::Optional<remote_exec::wire::SystemContext>* error_system
    );
    void udp_listen_ready(std::uint32_t stream_id);
    void udp_events(std::uint32_t stream_id, const SocketReadyEvents& events);
    void udp_stream_data(const std::shared_ptr<UdpRelay>& relay, OwnedBytes data);
    void udp_handle_datagram(
        const std::shared_ptr<UdpRelay>& relay,
        const std::string& peer,
        OwnedBytes data
    );
    void begin_udp_connect(const std::shared_ptr<ForwardEntry>& entry, std::uint32_t stream_id);
    void finish_udp_resolve(
        const std::shared_ptr<UdpRelay>& relay,
        const std::shared_ptr<SocketAddress>& destination,
        const std::exception_ptr& failure
    );
    std::shared_ptr<UdpPeer> udp_peer_for(
        const std::shared_ptr<UdpRelay>& relay,
        const std::string& peer
    );
    void udp_peer_ready(std::uint32_t stream_id, const std::string& peer);
    void close_udp_relay(const std::shared_ptr<UdpRelay>& relay, bool reset_mux);
    std::shared_ptr<UdpRelay> find_udp_relay(std::uint32_t stream_id) const;
    std::shared_ptr<TcpRelay> find_tcp_relay(std::uint32_t stream_id) const;
    std::shared_ptr<ForwardEntry> entry_for_stream(std::uint32_t stream_id) const;

    Options options_;
    bool closed_;
    std::uint16_t protocol_minor_;
    std::string broker_id;
    std::shared_ptr<MuxOwnership> ownership;
    std::map<std::pair<std::string, bool>, std::shared_ptr<ForwardEntry>> forwards_;
    // Routing index only: the role's child collection owns each resource.
    // A FIN changes direction facts; only actual retirement removes this index.
    std::map<std::uint32_t, std::weak_ptr<ForwardStreamOwner>> streams_;
    std::shared_ptr<MuxForwardRegistry> registry;
};

MuxForwardManager::Options::Options()
    : limits(nullptr), loop(nullptr), pool(nullptr), open_stream(), send(), reset(), queued_bytes(),
      registry() {
}

MuxForwardManager::Impl::Impl(const Options& value)
    : options_(value), closed_(false), protocol_minor_(0U), broker_id(), ownership(), forwards_(),
      registry(value.registry) {
}

MuxForwardManager::Impl::~Impl() {
    close();
}

MuxSendResult MuxForwardManager::Impl::flush_send(
    std::uint32_t stream_id,
    const std::shared_ptr<ForwardStreamOwner>& relay
) {
    if (closed_ || !options_.send)
        return MuxSendResult::Closed;
    const auto result = drain_pending(relay->pending_send, [&](OwnedBytes& bytes, bool finish) {
        return options_.send(stream_id, bytes, finish);
    });
    return result == PendingDrain::Backpressured ? MuxSendResult::Backpressured
           : result == PendingDrain::Closed      ? MuxSendResult::Closed
                                                 : MuxSendResult::Accepted;
}

MuxSendResult MuxForwardManager::Impl::queue_send(
    std::uint32_t stream_id,
    const std::shared_ptr<ForwardStreamOwner>& relay,
    OwnedBytes bytes,
    bool finish
) {
    std::size_t pending_bytes = 0U;
    for (const auto& pending : relay->pending_send)
        pending_bytes += pending.bytes.size();
    if (!queued_within_limit(stream_id, pending_bytes + bytes.size()))
        return MuxSendResult::Closed;
    relay->pending_send.push_back({std::move(bytes), finish});
    return flush_send(stream_id, relay);
}

MuxSendResult MuxForwardManager::Impl::send_envelope(
    std::uint32_t stream_id,
    const std::shared_ptr<ForwardStreamOwner>& relay,
    mux_session_detail::EncodedMessage message,
    bool finish
) {
    if (!mux_session_detail::message_allowed(message.kind(), protocol_minor_))
        return MuxSendResult::Closed;
    auto encoded = message.take_envelope(protocol_minor_);
    if (encoded.empty())
        return MuxSendResult::Closed;
    return queue_send(stream_id, relay, std::move(encoded), finish);
}

void MuxForwardManager::Impl::on_stream_writable(std::uint32_t stream_id) {
    if (closed_)
        return;
    if (const auto relay = find_tcp_relay(stream_id)) {
        const auto result = flush_send(stream_id, relay);
        if (result == MuxSendResult::Closed) {
            close_tcp_relay(relay, true);
            return;
        }
        tcp_update_interest(relay);
        tcp_finish(relay);
    } else if (const auto relay = find_udp_relay(stream_id)) {
        if (flush_send(stream_id, relay) == MuxSendResult::Closed) {
            close_udp_relay(relay, true);
            return;
        }
        udp_update_interest(relay);
    }
}

void MuxForwardManager::Impl::udp_update_interest(const std::shared_ptr<UdpRelay>& relay) {
    if (!relay || relay->closed || !options_.loop)
        return;
    const int interest =
        source_can_advance(relay->pending_send.empty(), false, queued_bytes(relay->stream_id))
            ? IO_READ
            : 0;
    if (relay->entry->role == ForwardRole::Listen && relay->entry->udp_socket.valid())
        options_.loop->set_interest(relay->entry->udp_socket.get(), interest);
    for (const auto& peer : relay->peers)
        if (peer.second->socket.valid())
            options_.loop->set_interest(peer.second->socket.get(), interest);
}

std::size_t MuxForwardManager::Impl::queued_bytes(std::uint32_t stream_id) const {
    return options_.queued_bytes ? options_.queued_bytes(stream_id) : 0U;
}

bool MuxForwardManager::Impl::queued_within_limit(
    std::uint32_t stream_id,
    std::size_t extra
) const {
    const std::shared_ptr<ForwardEntry> entry = entry_for_stream(stream_id);
    const unsigned long limit = entry ? entry->max_forward_queued_bytes : 0UL;
    if (limit == 0UL) {
        return false;
    }
    const std::size_t headroom = static_cast<std::size_t>(limit);
    const std::size_t queued = queued_bytes(stream_id);
    if (extra > headroom || queued > headroom - extra) {
        return false;
    }
    return true;
}

void MuxForwardManager::Impl::reset_stream(std::uint32_t stream_id) {
    if (options_.reset) {
        options_.reset(stream_id);
    }
}

MuxSendResult MuxForwardManager::Impl::send_datagram(
    const std::shared_ptr<UdpRelay>& relay,
    const std::string& peer,
    std::vector<std::uint8_t> data
) {
    const auto stream_id = relay->stream_id;
    if (!mux_session_detail::message_allowed(MessageKind::DatagramHeader, protocol_minor_)
        || !mux_session_detail::message_allowed(MessageKind::RawData, protocol_minor_)) {
        return MuxSendResult::Closed;
    }
    remote_exec::wire::DatagramHeader header;
    header.peer = peer;
    header.length = static_cast<std::uint32_t>(data.size());
    auto encoded_header =
        mux_session_detail::encode_message<MessageKind::DatagramHeader>(header, protocol_minor_)
            .take_envelope(protocol_minor_);
    auto encoded_data =
        mux_session_detail::EncodedMessage::raw_data_envelope(std::move(data), protocol_minor_);
    if (encoded_header.empty() || encoded_data.empty()) {
        return MuxSendResult::Closed;
    }
    encoded_header.append(std::move(encoded_data));
    const auto result = queue_send(stream_id, relay, std::move(encoded_header), false);
    udp_update_interest(relay);
    return result;
}

void MuxForwardManager::set_owner(
    const std::string& broker_id,
    const std::shared_ptr<MuxOwnership>& ownership,
    std::uint16_t protocol_minor
) {
    impl_->protocol_minor_ = protocol_minor;
    impl_->broker_id = broker_id;
    impl_->ownership = ownership;
}

bool MuxForwardManager::Impl::register_forward(
    const ForwardRegister& registration,
    std::string* error,
    std::string* endpoint,
    bool*,
    std::string* code,
    remote_exec::wire::Optional<remote_exec::wire::SystemContext>* system,
    const std::shared_ptr<ForwardEntry>& role
) {
    role->max_streams = options_.limits ? options_.limits->max_active_tcp_streams : 1UL;
    role->max_forward_queued_bytes =
        options_.limits ? options_.limits->max_tunnel_queued_bytes : 0UL;
    role->max_udp_peers = options_.limits ? options_.limits->max_udp_binds : 0UL;
    bool ok = true;
    if (registration.role == ForwardRole::Listen) {
        if (registration.protocol == ForwardProtocol::Tcp)
            ok = register_tcp_listener(
                role,
                registration.listen_endpoint,
                std::move(role->listener),
                role->bound_endpoint,
                error,
                endpoint,
                code,
                system
            );
        else
            ok = register_udp_listener(
                role,
                registration.listen_endpoint,
                std::move(role->udp_socket),
                role->bound_endpoint,
                error,
                endpoint,
                code,
                system
            );
    } else if (registration.connect_endpoint.empty()) {
        *error = "connect endpoint must not be empty";
        *code = "bad_request";
        ok = false;
    }
    if (ok) {
        auto expected = ForwardEntry::Phase::Preparing;
        ok = role->phase.compare_exchange_strong(expected, ForwardEntry::Phase::Attached);
    }
    return ok;
}

void MuxForwardManager::Impl::register_forward_async(
    const ForwardRegister& registration,
    const RegisterDone& done
) {
    const auto key =
        std::make_pair(registration.forward_id, registration.role == ForwardRole::Connect);
    const auto existing = forwards_.find(key);
    if (existing != forwards_.end()) {
        const auto role = existing->second;
        if (role->matches(registration)) {
            if (role->phase == ForwardEntry::Phase::Preparing && role->preparation) {
                role->preparation->callbacks.push_back(done);
                return;
            }
            if (role->phase == ForwardEntry::Phase::Attached) {
                done(registration_ack(
                    registration,
                    true,
                    role->bound_endpoint,
                    "",
                    "",
                    false,
                    remote_exec::wire::Optional<remote_exec::wire::SystemContext>()
                ));
                return;
            }
        }
        done(registration_ack(
            registration,
            false,
            "",
            "forward role is attached or retiring",
            "forward_already_attached",
            false,
            remote_exec::wire::Optional<remote_exec::wire::SystemContext>()
        ));
        return;
    }
    if (closed_ || registration.forward_id.empty()) {
        done(registration_ack(
            registration,
            false,
            "",
            "invalid forward registration",
            "unavailable",
            false,
            remote_exec::wire::Optional<remote_exec::wire::SystemContext>()
        ));
        return;
    }
    std::string error;
    bool quota = false;
    const std::weak_ptr<Impl> owner = shared_from_this();
    EventLoop* owner_loop = options_.loop;
    const auto role = registry->acquire(
        broker_id,
        registration,
        &error,
        &quota,
        [owner, owner_loop](
            const std::shared_ptr<ForwardEntry>& current,
            const std::function<void()>& completed
        ) {
            const auto self = owner.lock();
            if (!self) {
                completed();
                return;
            }
            owner_loop->post([self, current, completed]() {
                // This callback belongs to this exact owner, not a later
                // reattachment of the same role on a different loop.
                const auto found = self->forwards_.find(
                    std::make_pair(current->forward_id, current->role == ForwardRole::Connect)
                );
                if (found == self->forwards_.end() || found->second != current) {
                    completed();
                    return;
                }
                current->retired.push_back(completed);
                self->retire_role(current, ForwardEntry::Retirement::Remove);
            });
        }
    );
    if (!role) {
        done(registration_ack(
            registration,
            false,
            "",
            error,
            "forward_already_attached",
            quota,
            remote_exec::wire::Optional<remote_exec::wire::SystemContext>()
        ));
        return;
    }
    forwards_[key] = role;
    role->preparation = std::make_shared<PendingRegistration>(registration);
    role->preparation->callbacks.push_back(done);
    if (registration.role == ForwardRole::Connect || role->listener.valid()
        || role->udp_socket.valid()) {
        finish_registration(role);
        return;
    }
    const auto self = shared_from_this();
    EventLoop* loop = options_.loop;
    ++role->workers;
    const bool posted = options_.pool && loop && options_.pool->post([self, role, loop]() {
        const auto work = role->preparation;
        try {
            const auto protocol = role->protocol == ForwardProtocol::Tcp ? "tcp" : "udp";
            UniqueSocket socket(bind_port_forward_socket(
                normalize_port_forward_endpoint(role->listen_endpoint),
                protocol
            ));
            set_socket_nonblocking(socket.get(), true);
            work->bound_endpoint = socket_local_endpoint(socket.get());
            if (role->protocol == ForwardProtocol::Tcp)
                work->listener = std::move(socket);
            else
                work->udp_socket = std::move(socket);
        } catch (const PortForwardError& error) {
            work->error = exception_message(std::current_exception());
            work->error_code = error.code();
            work->error_system = error.system();
        } catch (...) {
            work->error = exception_message(std::current_exception());
            work->error_code = "internal_error";
        }
        loop->post([self, role]() {
            --role->workers;
            self->finish_registration(role);
        });
    });
    if (!posted) {
        --role->workers;
        role->preparation->error = "forward preparation worker queue is full";
        role->preparation->error_code = "busy";
        finish_registration(role);
    }
}

void MuxForwardManager::Impl::finish_registration(const std::shared_ptr<ForwardEntry>& role) {
    const auto work = role->preparation;
    if (!work)
        return;
    if (role->phase == ForwardEntry::Phase::Preparing) {
        if (work->listener.valid())
            role->listener = std::move(work->listener);
        if (work->udp_socket.valid())
            role->udp_socket = std::move(work->udp_socket);
        if (!work->bound_endpoint.empty())
            role->bound_endpoint = work->bound_endpoint;
    }
    work->listener.reset();
    work->udp_socket.reset();
    bool ok = false, quota = false;
    std::string error = work->error, code = work->error_code, endpoint;
    auto system = work->error_system;
    if (!closed_ && role->phase == ForwardEntry::Phase::Preparing && error.empty()) {
        try {
            ok = register_forward(
                work->registration,
                &error,
                &endpoint,
                &quota,
                &code,
                &system,
                role
            );
        } catch (const PortForwardError& failure) {
            error = exception_message(std::current_exception());
            code = failure.code();
            system = failure.system();
        } catch (...) {
            error = exception_message(std::current_exception());
            code = "internal_error";
        }
    }
    if (!ok && error.empty()) {
        error = "forward registration was cancelled";
        code = "unavailable";
    }
    if (!ok && code == "internal_error")
        log_message(
            LOG_ERROR,
            "forward",
            LogMessageBuilder("forward registration failed")
                .quoted_field("forward_id", role->forward_id)
                .quoted_field("broker_id", role->broker_id)
                .quoted_field("listen_endpoint", role->listen_endpoint)
                .quoted_field("connect_endpoint", role->connect_endpoint)
                .quoted_field("reason", error)
                .str()
        );
    const auto callbacks = work->callbacks;
    role->preparation.reset();
    if (!ok)
        retire_role(role, ForwardEntry::Retirement::Remove);
    for (const auto& callback : callbacks)
        callback(registration_ack(work->registration, ok, endpoint, error, code, quota, system));
    finish_retirement(role);
}

void MuxForwardManager::Impl::cancel_registration(const std::string& id, ForwardRole role) {
    const auto found = forwards_.find(std::make_pair(id, role == ForwardRole::Connect));
    if (found != forwards_.end() && found->second->phase == ForwardEntry::Phase::Preparing) {
        const auto role = found->second;
        retire_role(role, ForwardEntry::Retirement::Remove);
    }
}

void MuxForwardManager::Impl::remove_forward_async(
    const std::string& id,
    const std::function<void()>& done
) {
    EventLoop* loop = options_.loop;
    registry->remove(broker_id, id, [loop, done, id]() {
        loop->post([done, id]() {
            if (!done)
                return;
            try {
                done();
            } catch (...) {
                log_message(
                    LOG_ERROR,
                    "forward",
                    LogMessageBuilder("forward removal result notification failed")
                        .quoted_field("forward_id", id)
                        .quoted_field("reason", exception_message(std::current_exception()))
                        .str()
                );
            }
        });
    });
}
void MuxForwardManager::Impl::remove_forward(const std::string& id) {
    remove_forward_async(id, []() {});
}
void MuxForwardManager::Impl::retire_role(
    const std::shared_ptr<ForwardEntry>& role,
    ForwardEntry::Retirement reason
) {
    if (role->phase == ForwardEntry::Phase::Closed
        || role->phase == ForwardEntry::Phase::Detached) {
        const auto callbacks = role->retired;
        role->retired.clear();
        for (const auto& callback : callbacks)
            callback();
        return;
    }
    if (reason == ForwardEntry::Retirement::Remove)
        role->phase = ForwardEntry::Phase::Removing;
    else {
        auto expected = role->phase.load();
        while (expected != ForwardEntry::Phase::Removing
               && expected != ForwardEntry::Phase::Detaching
               && !role->phase.compare_exchange_weak(expected, ForwardEntry::Phase::Detaching)) {
        }
    }
    if (role->listener.valid() && options_.loop)
        options_.loop->remove(role->listener.get());
    if (role->udp_socket.valid() && options_.loop)
        options_.loop->remove(role->udp_socket.get());
    std::vector<std::shared_ptr<TcpRelay>> tcp;
    for (const auto& item : role->tcp)
        tcp.push_back(item.second);
    for (const auto& relay : tcp)
        close_tcp_relay(relay, true);
    std::vector<std::shared_ptr<UdpRelay>> udp;
    for (const auto& item : role->udp)
        udp.push_back(item.second);
    // Detached listeners keep only their socket; the old lane/peers are retired.
    UniqueSocket retained_udp;
    if (role->phase == ForwardEntry::Phase::Detaching)
        retained_udp = std::move(role->udp_socket);
    for (const auto& relay : udp)
        close_udp_relay(relay, true);
    if (retained_udp.valid())
        role->udp_socket = std::move(retained_udp);
    if (role->phase == ForwardEntry::Phase::Removing) {
        role->listener.reset();
        role->udp_socket.reset();
    }
    finish_retirement(role);
}
void MuxForwardManager::Impl::finish_retirement(const std::shared_ptr<ForwardEntry>& role) {
    if ((role->phase != ForwardEntry::Phase::Removing
         && role->phase != ForwardEntry::Phase::Detaching)
        || role->workers || role->preparation)
        return;
    const auto callbacks = role->retired;
    role->retired.clear();
    const auto key = std::make_pair(role->forward_id, role->role == ForwardRole::Connect);
    const auto found = forwards_.find(key);
    if (found != forwards_.end() && found->second == role)
        forwards_.erase(found);
    if (role->phase == ForwardEntry::Phase::Detaching
        && (role->listener.valid() || role->udp_socket.valid()))
        registry->detached(role);
    else
        registry->erase(role);
    for (const auto& callback : callbacks)
        callback();
}

bool MuxForwardManager::Impl::register_tcp_listener(
    const std::shared_ptr<ForwardEntry>& entry,
    const std::string& endpoint_value,
    UniqueSocket reused_socket,
    const std::string& reused_endpoint,
    std::string* error,
    std::string* bound_endpoint,
    std::string* error_code,
    remote_exec::wire::Optional<remote_exec::wire::SystemContext>* error_system
) {
    const std::string endpoint = normalize_port_forward_endpoint(endpoint_value);
    SOCKET raw = reused_socket.release();
    try {
        if (raw == INVALID_SOCKET) {
            throw std::runtime_error("prepared TCP listener is unavailable");
        }
        set_socket_nonblocking(raw, true);
    } catch (const PortForwardError& ex) {
        if (raw != INVALID_SOCKET) {
            close_socket(raw);
        }
        if (error != nullptr) {
            *error = forward_error_message(
                "opening tcp listener",
                endpoint,
                exception_message(std::current_exception())
            );
        }
        if (error_code != nullptr) {
            *error_code = ex.code();
        }
        if (error_system != nullptr) {
            *error_system = ex.system();
        }
        return false;
    } catch (...) {
        if (raw != INVALID_SOCKET) {
            close_socket(raw);
        }
        if (error != nullptr) {
            *error = forward_error_message(
                "opening tcp listener",
                endpoint,
                exception_message(std::current_exception())
            );
        }
        if (error_code != nullptr) {
            *error_code = "internal_error";
        }
        return false;
    }
    entry->listener.reset(raw);

    std::weak_ptr<Impl> weak = shared_from_this();
    if (options_.loop == nullptr
        || !options_.loop->add(raw, IO_READ, [weak, entry](const SocketReadyEvents&) {
               std::shared_ptr<Impl> self = weak.lock();
               if (self) {
                   self->accept_ready(entry);
               }
           })) {
        entry->listener.reset();
        if (error != nullptr) {
            *error = forward_error_message(
                "opening tcp listener",
                endpoint,
                "event loop rejected socket"
            );
        }
        if (error_code != nullptr) {
            *error_code = "port_bind_failed";
        }
        return false;
    }

    if (bound_endpoint != nullptr) {
        try {
            *bound_endpoint =
                reused_endpoint.empty() ? socket_local_endpoint(raw) : reused_endpoint;
            entry->bound_endpoint = *bound_endpoint;
        } catch (const PortForwardError& ex) {
            options_.loop->remove(raw);
            entry->listener.reset();
            if (error != nullptr) {
                *error = forward_error_message(
                    "opening tcp listener",
                    endpoint,
                    exception_message(std::current_exception())
                );
            }
            if (error_code != nullptr) {
                *error_code = ex.code();
            }
            if (error_system != nullptr) {
                *error_system = ex.system();
            }
            return false;
        } catch (...) {
            options_.loop->remove(raw);
            entry->listener.reset();
            if (error != nullptr) {
                *error = forward_error_message(
                    "opening tcp listener",
                    endpoint,
                    exception_message(std::current_exception())
                );
            }
            if (error_code != nullptr) {
                *error_code = "internal_error";
            }
            return false;
        }
    }
    return true;
}

bool MuxForwardManager::Impl::register_udp_listener(
    const std::shared_ptr<ForwardEntry>& entry,
    const std::string& endpoint_value,
    UniqueSocket reused_socket,
    const std::string& reused_endpoint,
    std::string* error,
    std::string* bound_endpoint,
    std::string* error_code,
    remote_exec::wire::Optional<remote_exec::wire::SystemContext>* error_system
) {
    const std::string endpoint = normalize_port_forward_endpoint(endpoint_value);
    SOCKET raw = reused_socket.release();
    try {
        if (raw == INVALID_SOCKET) {
            throw std::runtime_error("prepared UDP listener is unavailable");
        }
        set_socket_nonblocking(raw, true);
    } catch (const PortForwardError& ex) {
        if (raw != INVALID_SOCKET) {
            close_socket(raw);
        }
        if (error != nullptr) {
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                exception_message(std::current_exception())
            );
        }
        if (error_code != nullptr) {
            *error_code = ex.code();
        }
        if (error_system != nullptr) {
            *error_system = ex.system();
        }
        return false;
    } catch (...) {
        if (raw != INVALID_SOCKET) {
            close_socket(raw);
        }
        if (error != nullptr) {
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                exception_message(std::current_exception())
            );
        }
        if (error_code != nullptr) {
            *error_code = "internal_error";
        }
        return false;
    }

    std::string bound;
    try {
        bound = reused_endpoint.empty() ? socket_local_endpoint(raw) : reused_endpoint;
    } catch (const PortForwardError& ex) {
        close_socket(raw);
        if (error != nullptr) {
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                exception_message(std::current_exception())
            );
        }
        if (error_code != nullptr) {
            *error_code = ex.code();
        }
        if (error_system != nullptr) {
            *error_system = ex.system();
        }
        return false;
    } catch (...) {
        close_socket(raw);
        if (error != nullptr) {
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                exception_message(std::current_exception())
            );
        }
        if (error_code != nullptr) {
            *error_code = "internal_error";
        }
        return false;
    }

    std::uint32_t stream_id = 0U;
    if (!options_.open_stream || !options_.open_stream(&stream_id)) {
        close_socket(raw);
        if (error != nullptr) {
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                "unable to open forward stream"
            );
        }
        return false;
    }
    if (closed_) {
        close_socket(raw);
        if (error != nullptr) {
            *error =
                forward_error_message("opening udp listener", endpoint, "mux connection closed");
        }
        return false;
    }

    entry->udp_socket.reset(raw);

    std::shared_ptr<UdpRelay> relay(new UdpRelay());
    relay->entry = entry;
    relay->stream_id = stream_id;
    relay->input = std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
    entry->udp[stream_id] = relay;
    streams_[stream_id] = relay;

    remote_exec::wire::ForwardAccept accept;
    accept.forward_id = entry->forward_id;
    accept.stream_seq = 0U;
    accept.peer = std::string();
    auto message =
        mux_session_detail::encode_message<MessageKind::ForwardAccept>(accept, protocol_minor_);
    if (send_envelope(stream_id, relay, std::move(message), false) == MuxSendResult::Closed) {
        close_udp_relay(relay, true);
        if (error)
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                "unable to send forward accept"
            );
        return false;
    }

    std::weak_ptr<Impl> weak = shared_from_this();
    if (options_.loop == nullptr
        || !options_.loop->add(
            raw,
            source_can_advance(relay->pending_send.empty(), false, queued_bytes(stream_id))
                ? IO_READ
                : 0,
            [weak, stream_id](const SocketReadyEvents& events) {
                std::shared_ptr<Impl> self = weak.lock();
                if (self) {
                    self->udp_events(stream_id, events);
                }
            }
        )) {
        relay->entry->udp.erase(stream_id);
        streams_.erase(stream_id);
        entry->udp_socket.reset();
        reset_stream(stream_id);

        if (error != nullptr) {
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                "event loop rejected socket"
            );
        }
        return false;
    }

    entry->bound_endpoint = bound;
    if (bound_endpoint != nullptr) {
        *bound_endpoint = bound;
    }
    return true;
}

void MuxForwardManager::Impl::accept_ready(const std::shared_ptr<ForwardEntry>& entry) {
    if (closed_ || !entry || entry->phase != ForwardEntry::Phase::Attached
        || !entry->listener.valid()) {
        return;
    }
    for (int i = 0; i < FORWARD_ACCEPTS_PER_EVENT; ++i) {
        if (closed_ || entry->phase != ForwardEntry::Phase::Attached || !entry->listener.valid()) {
            return;
        }
        sockaddr_storage peer_address;
        std::memset(&peer_address, 0, sizeof(peer_address));
        socklen_t peer_len = sizeof(peer_address);
        const SOCKET accepted = accept_port_forward_peer(
            entry->listener.get(),
            reinterpret_cast<sockaddr*>(&peer_address),
            &peer_len
        );
        if (accepted == INVALID_SOCKET) {
            const int error = last_socket_error();
            if (would_block_error(error)) {
                return;
            }
            report_forward_failure(
                entry,
                entry->connect_diagnostics,
                0U,
                "TCP accept",
                socket_error_message("accept", error)
            );
            return;
        }
        if (!socket_set_nonblocking(accepted, true)) {
            const auto failure = socket_error_message("setting accepted TCP socket non-blocking");
            close_socket(accepted);
            report_forward_failure(entry, entry->connect_diagnostics, 0U, "TCP accept", failure);
            continue;
        }
        if (entry->phase != ForwardEntry::Phase::Attached
            || entry->tcp.size() >= entry->max_streams) {
            close_socket(accepted);
            continue;
        }

        std::uint32_t stream_id = 0U;
        if (!options_.open_stream || !options_.open_stream(&stream_id)) {
            close_socket(accepted);
            continue;
        }
        if (closed_ || entry->phase != ForwardEntry::Phase::Attached) {
            close_socket(accepted);
            if (options_.reset) {
                options_.reset(stream_id);
            }
            return;
        }

        std::shared_ptr<TcpRelay> relay(new TcpRelay());
        relay->entry = entry;
        relay->stream_id = stream_id;
        relay->input =
            std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
        relay->socket = make_socket_stream(UniqueSocket(accepted));

        entry->tcp[stream_id] = relay;
        streams_[stream_id] = relay;

        std::weak_ptr<Impl> weak = shared_from_this();
        const SOCKET fd = relay->socket->native_fd();
        if (options_.loop == nullptr
            || !options_.loop->add(fd, IO_READ, [weak, stream_id](const SocketReadyEvents& events) {
                   std::shared_ptr<Impl> self = weak.lock();
                   if (self) {
                       self->tcp_events(stream_id, events);
                   }
               })) {
            relay->closed = true;
            relay->entry->tcp.erase(stream_id);
            streams_.erase(stream_id);
            relay->socket->close();
            reset_stream(stream_id);

            continue;
        }

        remote_exec::wire::ForwardAccept accept;
        accept.forward_id = entry->forward_id;
        accept.stream_seq = entry->next_stream_seq++;
        accept.peer =
            printable_port_forward_endpoint(reinterpret_cast<sockaddr*>(&peer_address), peer_len);
        auto message =
            mux_session_detail::encode_message<MessageKind::ForwardAccept>(accept, protocol_minor_);
        if (send_envelope(stream_id, relay, std::move(message), false) == MuxSendResult::Closed)
            close_tcp_relay(relay, true);
        else
            tcp_update_interest(relay);
    }
}

std::shared_ptr<MuxForwardManager::Impl::ForwardEntry> MuxForwardManager::Impl::entry_for_stream(
    std::uint32_t id
) const {
    const auto found = streams_.find(id);
    const auto stream =
        found == streams_.end() ? std::shared_ptr<ForwardStreamOwner>() : found->second.lock();
    return stream ? stream->role_owner() : std::shared_ptr<ForwardEntry>();
}
std::shared_ptr<MuxForwardManager::Impl::TcpRelay> MuxForwardManager::Impl::find_tcp_relay(
    std::uint32_t id
) const {
    const auto found = streams_.find(id);
    return found == streams_.end() ? std::shared_ptr<TcpRelay>()
                                   : std::dynamic_pointer_cast<TcpRelay>(found->second.lock());
}
std::shared_ptr<MuxForwardManager::Impl::UdpRelay> MuxForwardManager::Impl::find_udp_relay(
    std::uint32_t id
) const {
    const auto found = streams_.find(id);
    return found == streams_.end() ? std::shared_ptr<UdpRelay>()
                                   : std::dynamic_pointer_cast<UdpRelay>(found->second.lock());
}
bool MuxForwardManager::Impl::owns_stream(std::uint32_t id) const {
    const auto found = streams_.find(id);
    return found != streams_.end() && !found->second.expired();
}

void MuxForwardManager::Impl::tcp_events(std::uint32_t stream_id, const SocketReadyEvents& events) {
    const std::shared_ptr<TcpRelay> relay = find_tcp_relay(stream_id);
    if (!relay || relay->closed || !relay->socket) {
        return;
    }
    try {
        if (events.readable || events.exceptional)
            tcp_socket_readable(relay);
        if (!relay->closed && (events.writable || events.exceptional))
            tcp_pump_to_socket(relay);
    } catch (...) {
        report_forward_failure(
            relay->entry,
            relay->entry->connect_diagnostics,
            stream_id,
            "TCP relay",
            exception_message(std::current_exception())
        );
        close_tcp_relay(relay, true);
    }
}

void MuxForwardManager::Impl::tcp_socket_readable(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed || !relay->socket || relay->socket_read_eof
        || !source_can_advance(
            relay->pending_send.empty(),
            false,
            queued_bytes(relay->stream_id)
        )) {
        return;
    }
    char buffer[FORWARD_READ_CHUNK];
    const ReadResult result = relay->socket->read(buffer, sizeof(buffer));
    if (result.status == IoStatus::Ok) {
        if (result.bytes == 0U) {
            relay->socket_read_eof = true;
            tcp_send_fin(relay);
            tcp_update_interest(relay);
            tcp_finish(relay);
            return;
        }
        if (!queued_within_limit(relay->stream_id, result.bytes)) {
            reset_stream(relay->stream_id);
            close_tcp_relay(relay, false);
            return;
        }
        std::vector<std::uint8_t> data(
            reinterpret_cast<std::uint8_t*>(buffer),
            reinterpret_cast<std::uint8_t*>(buffer) + result.bytes
        );
        const auto sent = queue_send(relay->stream_id, relay, OwnedBytes(std::move(data)), false);
        if (sent == MuxSendResult::Closed) {
            close_tcp_relay(relay, true);
            return;
        }
        if (sent == MuxSendResult::Backpressured) {
            tcp_update_interest(relay);
            return;
        }
        if (relay->closed) {
            return;
        }
        tcp_update_interest(relay);
        return; // Wait for this application's block to leave transport before reading more.
    }
    if (result.status == IoStatus::WouldBlock) {
        return;
    }
    if (result.status == IoStatus::Eof) {
        relay->socket_read_eof = true;
        tcp_send_fin(relay);
        tcp_update_interest(relay);
        tcp_finish(relay);
        return;
    }
    report_forward_failure(
        relay->entry,
        relay->entry->connect_diagnostics,
        relay->stream_id,
        "TCP read",
        relay->socket->failure()
    );
    reset_stream(relay->stream_id);
    close_tcp_relay(relay, false);
    return;
}

void MuxForwardManager::Impl::tcp_mux_data(
    const std::shared_ptr<TcpRelay>& relay,
    OwnedBytes data
) {
    if (!relay || relay->closed || relay->mux_eof)
        return;
    if (!relay->input->append(std::move(data))) {
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }
    const auto limit = relay->entry ? relay->entry->max_forward_queued_bytes : 0UL;
    const auto incoming = relay->input->size();
    if (!limit || incoming > limit || relay->to_socket.size() > limit - incoming) {
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }
    relay->to_socket.append(relay->input->take_raw(incoming));
    tcp_update_interest(relay);
    tcp_pump_to_socket(relay);
}

void MuxForwardManager::Impl::tcp_pump_to_socket(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed || !relay->socket) {
        return;
    }
    while (!relay->to_socket.empty()) {
        const auto part = relay->to_socket.front();
        const WriteResult result =
            relay->socket->write(reinterpret_cast<const char*>(part.data), part.size);
        if (result.status == IoStatus::Ok) {
            if (result.bytes == 0U) {
                break;
            }
            relay->to_socket.consume(result.bytes);
            relay->input->complete(result.bytes);
            continue;
        }
        if (result.status == IoStatus::WouldBlock) {
            tcp_update_interest(relay);
            return;
        }
        report_forward_failure(
            relay->entry,
            relay->entry->connect_diagnostics,
            relay->stream_id,
            "TCP write",
            relay->socket->failure()
        );
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }

    relay->to_socket.clear();
    // Fully drained directions need only physical release. A redundant native
    // shutdown must not turn successful retirement into an operation failure.
    tcp_finish(relay);
    if (relay->closed)
        return;
    if (relay->mux_eof && !relay->send_shutdown) {
        if (relay->send_shutdown_retry) {
            tcp_update_interest(relay);
            return;
        }
        if (shutdown_port_forward_send(relay->socket->native_fd()) != 0) {
            const int error = last_socket_error();
            if (options_.loop != nullptr
                && socket_send_shutdown_pending_error(relay->socket->native_fd(), error)) {
                const auto now = platform::monotonic_ms();
                if (!relay->send_shutdown_deadline)
                    relay->send_shutdown_deadline = now + 1000U;
                if (now < relay->send_shutdown_deadline) {
                    const std::weak_ptr<Impl> weak = shared_from_this();
                    const std::weak_ptr<TcpRelay> pending = relay;
                    relay->send_shutdown_retry = options_.loop->add_timer(
                        std::min(now + 10U, relay->send_shutdown_deadline),
                        [weak, pending](EventLoop::TimerKey fired) {
                            const auto self = weak.lock();
                            const auto current = pending.lock();
                            if (self && current && current->send_shutdown_retry.consume(fired))
                                self->tcp_pump_to_socket(current);
                        }
                    );
                    if (relay->send_shutdown_retry) {
                        tcp_update_interest(relay);
                        return;
                    }
                }
            }
            report_forward_failure(
                relay->entry,
                relay->entry->connect_diagnostics,
                relay->stream_id,
                "TCP shutdown send",
                socket_error_message("shutdown send", error)
            );
            close_tcp_relay(relay, true);
            return;
        }
        relay->send_shutdown = true;
        relay->send_shutdown_deadline = 0U;
    }
    tcp_update_interest(relay);
    tcp_finish(relay);
}

void MuxForwardManager::Impl::tcp_update_interest(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed || !relay->socket || options_.loop == nullptr) {
        return;
    }
    int interest = 0;
    if (!relay->socket_read_eof
        && source_can_advance(relay->pending_send.empty(), false, queued_bytes(relay->stream_id))) {
        interest |= IO_READ;
    }
    if (!relay->to_socket.empty()) {
        interest |= IO_WRITE;
    }
    options_.loop->set_interest(relay->socket->native_fd(), interest);
}

void MuxForwardManager::Impl::tcp_send_fin(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed) {
        return;
    }
    if (queue_send(relay->stream_id, relay, OwnedBytes(), true) == MuxSendResult::Closed)
        close_tcp_relay(relay, true);
}

void MuxForwardManager::Impl::tcp_finish(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed) {
        return;
    }
    if (relay->socket_read_eof && relay->mux_eof && relay->to_socket.empty()
        && relay->pending_send.empty()) {
        close_tcp_relay(relay, false);
    }
}

void MuxForwardManager::Impl::close_tcp_relay(
    const std::shared_ptr<TcpRelay>& relay,
    bool reset_mux
) {
    if (!relay || relay->closed) {
        return;
    }
    relay->closed = true;
    relay->send_shutdown_retry.cancel();
    relay->send_shutdown_deadline = 0U;
    relay->pending_send.clear();
    const std::uint32_t stream_id = relay->stream_id;
    if (relay->socket) {
        if (options_.loop != nullptr) {
            options_.loop->remove(relay->socket->native_fd());
        }
        relay->socket->close();
    }
    relay->entry->tcp.erase(stream_id);
    streams_.erase(stream_id);
    if (reset_mux) {
        reset_stream(stream_id);
    }
}

std::shared_ptr<MuxForwardManager::Impl::TcpRelay> MuxForwardManager::Impl::begin_tcp_connect(
    const std::shared_ptr<ForwardEntry>& entry,
    std::uint32_t stream_id
) {
    if (!entry || entry->phase != ForwardEntry::Phase::Attached
        || entry->role != ForwardRole::Connect) {
        reset_stream(stream_id);

        return std::shared_ptr<TcpRelay>();
    }
    if (entry->tcp.size() >= entry->max_streams) {
        reset_stream(stream_id);

        return std::shared_ptr<TcpRelay>();
    }

    std::shared_ptr<TcpRelay> relay(new TcpRelay());
    relay->entry = entry;
    relay->stream_id = stream_id;
    relay->input = std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
    entry->tcp[stream_id] = relay;
    streams_[stream_id] = relay;

    std::shared_ptr<UniqueSocket> holder(new UniqueSocket());
    const std::string endpoint = entry->connect_endpoint;
    const unsigned long timeout = options_.limits != nullptr
                                      ? options_.limits->connect_timeout_ms
                                      : DEFAULT_PORT_FORWARD_CONNECT_TIMEOUT_MS;

    if (options_.pool == nullptr) {
        std::exception_ptr failure;
        try {
            holder->reset(connect_port_forward_socket(endpoint, "tcp", timeout));
            set_socket_nonblocking(holder->get(), true);
        } catch (...) {
            failure = std::current_exception();
            holder->reset();
        }
        finish_tcp_connect(relay, holder, failure);
        return relay;
    }

    const auto self = shared_from_this();
    ++entry->workers;
    const bool posted = options_.pool->post([self, relay, holder, endpoint, timeout]() {
        std::exception_ptr failure;
        try {
            holder->reset(connect_port_forward_socket(endpoint, "tcp", timeout));
            set_socket_nonblocking(holder->get(), true);
        } catch (...) {
            failure = std::current_exception();
            holder->reset();
        }
        self->options_.loop->post([self, relay, holder, failure]() {
            try {
                self->finish_tcp_connect(relay, holder, failure);
            } catch (...) {
                report_forward_failure(
                    relay->entry,
                    relay->entry->connect_diagnostics,
                    relay->stream_id,
                    "install TCP connection",
                    exception_message(std::current_exception())
                );
                self->close_tcp_relay(relay, true);
            }
            holder->reset();
            --relay->entry->workers;
            self->finish_retirement(relay->entry);
        });
    });
    if (!posted) {
        --entry->workers;
        reset_stream(stream_id);
        close_tcp_relay(relay, false);
    }
    return relay;
}

void MuxForwardManager::Impl::finish_tcp_connect(
    const std::shared_ptr<TcpRelay>& relay,
    const std::shared_ptr<UniqueSocket>& socket,
    const std::exception_ptr& failure
) {
    if (!relay || relay->closed || relay->entry->phase != ForwardEntry::Phase::Attached) {
        return;
    }
    if (failure || !socket || !socket->valid()) {
        report_forward_failure(
            relay->entry,
            relay->entry->connect_diagnostics,
            relay->stream_id,
            "TCP connect",
            failure ? exception_message(failure) : "connection returned no socket"
        );
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }
    if (closed_) {
        socket->reset();
        close_tcp_relay(relay, false);
        return;
    }

    relay->socket = make_socket_stream(UniqueSocket(socket->release()));

    std::weak_ptr<Impl> weak = shared_from_this();
    const std::uint32_t stream_id = relay->stream_id;
    const SOCKET fd = relay->socket->native_fd();
    if (options_.loop == nullptr
        || !options_.loop->add(fd, IO_READ, [weak, stream_id](const SocketReadyEvents& events) {
               std::shared_ptr<Impl> self = weak.lock();
               if (self) {
                   self->tcp_events(stream_id, events);
               }
           })) {
        report_forward_failure(
            relay->entry,
            relay->entry->connect_diagnostics,
            stream_id,
            "install TCP connection",
            "event loop rejected the connected socket"
        );
        reset_stream(stream_id);
        close_tcp_relay(relay, false);
        return;
    }
    report_connect_recovery(relay->entry);

    if (!relay->to_socket.empty()) {
        options_.loop->set_interest(fd, IO_READ | IO_WRITE);
    }
    tcp_pump_to_socket(relay);
    tcp_update_interest(relay);
    tcp_finish(relay);
}

void MuxForwardManager::Impl::on_dial(
    std::uint32_t stream_id,
    const ForwardDial& dial,
    std::shared_ptr<remote_exec::mux::ReceiveInput> input
) {
    if (closed_) {
        reset_stream(stream_id);
        return;
    }
    std::map<std::pair<std::string, bool>, std::shared_ptr<ForwardEntry>>::iterator it =
        forwards_.find(std::make_pair(dial.forward_id, true));
    if (it == forwards_.end() || it->second->phase != ForwardEntry::Phase::Attached) {
        reset_stream(stream_id);

        return;
    }
    const std::shared_ptr<ForwardEntry> entry = it->second;
    if (entry->role != ForwardRole::Connect) {
        reset_stream(stream_id);

        return;
    }
    if (entry->protocol == ForwardProtocol::Tcp) {
        const auto relay = begin_tcp_connect(entry, stream_id);
        if (relay && !relay->closed && input) {
            relay->input = std::move(input);
            tcp_mux_data(relay, OwnedBytes());
        }
    } else {
        begin_udp_connect(entry, stream_id);
        const auto relay = find_udp_relay(stream_id);
        if (relay && input) {
            relay->input = std::move(input);
            udp_stream_data(relay, OwnedBytes());
        }
    }
}

void MuxForwardManager::Impl::on_stream_data(std::uint32_t stream_id, OwnedBytes data) {
    if (closed_) {
        return;
    }
    const std::shared_ptr<TcpRelay> tcp = find_tcp_relay(stream_id);
    if (tcp) {
        tcp_mux_data(tcp, std::move(data));
        return;
    }
    const std::shared_ptr<UdpRelay> udp = find_udp_relay(stream_id);
    if (udp) {
        udp_stream_data(udp, std::move(data));
        return;
    }
    reset_stream(stream_id);
}

void MuxForwardManager::Impl::on_stream_closed(std::uint32_t stream_id) {
    const std::shared_ptr<TcpRelay> tcp = find_tcp_relay(stream_id);
    if (tcp) {
        tcp->mux_eof = true;
        tcp_pump_to_socket(tcp);
        tcp_finish(tcp);
        return;
    }
    const std::shared_ptr<UdpRelay> udp = find_udp_relay(stream_id);
    if (udp) {
        close_udp_relay(udp, false);
        return;
    }
}

void MuxForwardManager::Impl::on_stream_reset(std::uint32_t stream_id) {
    const std::shared_ptr<TcpRelay> tcp = find_tcp_relay(stream_id);
    if (tcp) {
        close_tcp_relay(tcp, false);
        return;
    }
    const std::shared_ptr<UdpRelay> udp = find_udp_relay(stream_id);
    if (udp) {
        close_udp_relay(udp, false);
        return;
    }
}

void MuxForwardManager::Impl::close() {
    if (closed_)
        return;
    closed_ = true;
    std::vector<std::shared_ptr<ForwardEntry>> roles;
    for (const auto& item : forwards_)
        roles.push_back(item.second);
    for (const auto& role : roles)
        retire_role(role, ForwardEntry::Retirement::Detach);
}

// UDP forwarding -----------------------------------------------------------

void MuxForwardManager::Impl::udp_events(std::uint32_t stream_id, const SocketReadyEvents& events) {
    if (events.readable || events.exceptional) {
        udp_listen_ready(stream_id);
    }
}

void MuxForwardManager::Impl::udp_listen_ready(std::uint32_t stream_id) {
    const std::shared_ptr<UdpRelay> relay = find_udp_relay(stream_id);
    if (!relay || relay->closed || relay->entry->role != ForwardRole::Listen || !relay->entry
        || !relay->entry->udp_socket.valid()
        || !source_can_advance(
            relay->pending_send.empty(),
            false,
            queued_bytes(relay->stream_id)
        )) {
        return;
    }
    char buffer[FORWARD_UDP_BUFFER];
    sockaddr_storage peer_address;
    std::memset(&peer_address, 0, sizeof(peer_address));
    socklen_t peer_len = sizeof(peer_address);
    const int received = recv_port_forward_datagram(
        relay->entry->udp_socket.get(),
        buffer,
        sizeof(buffer),
        reinterpret_cast<sockaddr*>(&peer_address),
        &peer_len
    );
    if (received < 0) {
        const int error = last_socket_error();
        if (!would_block_error(error) && !udp_peer_unreachable_receive_error(error))
            report_forward_failure(
                relay->entry,
                relay->io_diagnostics,
                stream_id,
                "UDP receive",
                socket_error_message("recvfrom", error)
            );
        return;
    }
    const std::string peer =
        printable_port_forward_endpoint(reinterpret_cast<sockaddr*>(&peer_address), peer_len);
    std::vector<std::uint8_t> data(
        reinterpret_cast<std::uint8_t*>(buffer),
        reinterpret_cast<std::uint8_t*>(buffer) + received
    );
    const auto sent = send_datagram(relay, peer, std::move(data));
    if (sent == MuxSendResult::Closed) {
        close_udp_relay(relay, true);
        return;
    }
    return; // One datagram owns admission until its application block drains.
}

void MuxForwardManager::Impl::udp_stream_data(
    const std::shared_ptr<UdpRelay>& relay,
    OwnedBytes data
) {
    if (!relay || relay->closed) {
        return;
    }
    if (!relay->input->append(std::move(data))) {
        reset_stream(relay->stream_id);
        close_udp_relay(relay, false);
        return;
    }
    if (!relay->pending_datagrams.empty())
        return;
    for (;;) {
        remote_exec::mux::Envelope message;
        const std::uint64_t length = relay->pending_length;
        const auto status = relay->input->next(
            protocol_minor_,
            &message,
            relay->pending_peer.empty() ? nullptr : &length
        );
        const auto kind = message.kind;
        auto& body = message.body;
        if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
            return;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            reset_stream(relay->stream_id);
            close_udp_relay(relay, false);
            return;
        }

        if (kind == MessageKind::DatagramHeader) {
            remote_exec::wire::DatagramHeader header;
            std::string error;
            if (!relay->pending_peer.empty()
                || !mux_session_detail::decode_message<
                    MessageKind::DatagramHeader>(kind, body, &header, protocol_minor_, &error)
                || header.peer.empty() || header.length > FORWARD_UDP_BUFFER) {
                reset_stream(relay->stream_id);
                close_udp_relay(relay, false);
                return;
            }
            relay->input->complete(message.wire_bytes);
            relay->pending_peer = header.peer;
            relay->pending_length = header.length;
        } else if (kind == MessageKind::RawData) {
            if (relay->pending_peer.empty() || body.size() != relay->pending_length) {
                reset_stream(relay->stream_id);
                close_udp_relay(relay, false);
                return;
            }
            const std::string peer = relay->pending_peer;
            relay->pending_peer.clear();
            udp_handle_datagram(relay, peer, std::move(body));
            if (relay->closed)
                return;
            if (!relay->pending_datagrams.empty()) {
                relay->pending_input_bytes = message.wire_bytes;
                return;
            }
            relay->input->complete(message.wire_bytes);
        } else if (kind == MessageKind::Error) {
            close_udp_relay(relay, false);
            return;
        } else {
            reset_stream(relay->stream_id);
            close_udp_relay(relay, false);
            return;
        }
        if (relay->closed) {
            return;
        }
    }
}

void MuxForwardManager::Impl::udp_handle_datagram(
    const std::shared_ptr<UdpRelay>& relay,
    const std::string& peer,
    OwnedBytes data
) {
    if (!relay || relay->closed) {
        return;
    }
    data.make_contiguous();
    const auto view = data.front();
    if (relay->entry->role == ForwardRole::Listen) {
        if (!relay->entry || !relay->entry->udp_socket.valid()) {
            return;
        }
        try {
            const SocketAddress address = parse_port_forward_peer(peer);
            const char* payload = data.empty() ? "" : reinterpret_cast<const char*>(view.data);
            const int sent = send_port_forward_datagram(
                relay->entry->udp_socket.get(),
                payload,
                data.size(),
                address.sockaddr_ptr(),
                address.address_len
            );
            if (sent < 0) {
                const int error = last_socket_error();
                if (!would_block_error(error))
                    report_forward_failure(
                        relay->entry,
                        relay->io_diagnostics,
                        relay->stream_id,
                        "UDP send",
                        socket_error_message("sendto", error)
                    );
            }
        } catch (...) {
            report_forward_failure(
                relay->entry,
                relay->io_diagnostics,
                relay->stream_id,
                "UDP peer",
                exception_message(std::current_exception())
            );
            return;
        }
        return;
    }

    if (relay->destination.family == 0) {
        const unsigned long limit = relay->entry ? relay->entry->max_forward_queued_bytes : 0UL;
        const std::size_t headroom = static_cast<std::size_t>(limit);
        const std::size_t peer_bytes = peer.size();
        const std::size_t envelope_overhead = 64U;
        if (limit == 0UL || data.size() > headroom || peer_bytes > headroom - data.size()
            || envelope_overhead > headroom - data.size() - peer_bytes) {
            reset_stream(relay->stream_id);
            close_udp_relay(relay, false);
            return;
        }
        const std::size_t queued_cost = data.size() + peer_bytes + envelope_overhead;
        if (relay->pending_bytes > headroom - queued_cost) {
            reset_stream(relay->stream_id);
            close_udp_relay(relay, false);
            return;
        }
        relay->pending_datagrams.push_back(std::make_pair(peer, std::move(data)));
        relay->pending_bytes += queued_cost;
        return;
    }
    const std::shared_ptr<UdpPeer> socket = udp_peer_for(relay, peer);
    if (!socket || !socket->socket.valid()) {
        return;
    }
    const char* payload = data.empty() ? "" : reinterpret_cast<const char*>(view.data);
    const int sent = send_port_forward_datagram(
        socket->socket.get(),
        payload,
        data.size(),
        relay->destination.sockaddr_ptr(),
        relay->destination.address_len
    );
    if (sent < 0) {
        const int error = last_socket_error();
        if (!would_block_error(error))
            report_forward_failure(
                relay->entry,
                relay->io_diagnostics,
                relay->stream_id,
                "UDP send",
                socket_error_message("sendto", error)
            );
    }
}

void MuxForwardManager::Impl::begin_udp_connect(
    const std::shared_ptr<ForwardEntry>& entry,
    std::uint32_t stream_id
) {
    if (!entry || entry->phase != ForwardEntry::Phase::Attached
        || entry->role != ForwardRole::Connect) {
        reset_stream(stream_id);

        return;
    }
    std::shared_ptr<UdpRelay> relay(new UdpRelay());
    relay->entry = entry;
    relay->stream_id = stream_id;
    relay->input = std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
    entry->udp[stream_id] = relay;
    streams_[stream_id] = relay;

    std::shared_ptr<SocketAddress> destination(new SocketAddress());
    const std::string endpoint = entry->connect_endpoint;

    if (options_.pool == nullptr) {
        std::exception_ptr failure;
        try {
            *destination = parse_port_forward_peer(endpoint);
        } catch (...) {
            failure = std::current_exception();
        }
        finish_udp_resolve(relay, destination, failure);
        return;
    }

    const auto self = shared_from_this();
    ++entry->workers;
    const bool posted = options_.pool->post([self, relay, destination, endpoint]() {
        std::exception_ptr failure;
        try {
            *destination = parse_port_forward_peer(endpoint);
        } catch (...) {
            failure = std::current_exception();
        }
        self->options_.loop->post([self, relay, destination, failure]() {
            try {
                self->finish_udp_resolve(relay, destination, failure);
            } catch (...) {
                report_forward_failure(
                    relay->entry,
                    relay->entry->connect_diagnostics,
                    relay->stream_id,
                    "install UDP destination",
                    exception_message(std::current_exception())
                );
                self->close_udp_relay(relay, true);
            }
            --relay->entry->workers;
            self->finish_retirement(relay->entry);
        });
    });
    if (!posted) {
        --entry->workers;
        reset_stream(stream_id);
        close_udp_relay(relay, false);
    }
}

void MuxForwardManager::Impl::finish_udp_resolve(
    const std::shared_ptr<UdpRelay>& relay,
    const std::shared_ptr<SocketAddress>& destination,
    const std::exception_ptr& failure
) {
    if (!relay || relay->closed || relay->entry->phase != ForwardEntry::Phase::Attached) {
        return;
    }
    if (failure || !destination || destination->family == 0) {
        report_forward_failure(
            relay->entry,
            relay->entry->connect_diagnostics,
            relay->stream_id,
            "resolve UDP destination",
            failure ? exception_message(failure) : "resolution returned no address"
        );
        reset_stream(relay->stream_id);
        close_udp_relay(relay, false);
        return;
    }
    relay->destination = *destination;
    report_connect_recovery(relay->entry);

    if (!relay->pending_datagrams.empty()) {
        std::deque<std::pair<std::string, OwnedBytes>> pending;
        pending.swap(relay->pending_datagrams);
        relay->pending_bytes = 0U;
        for (std::size_t i = 0; i < pending.size(); ++i) {
            if (relay->closed) {
                return;
            }
            udp_handle_datagram(relay, pending[i].first, std::move(pending[i].second));
        }
    }
    relay->input->complete(relay->pending_input_bytes);
    relay->pending_input_bytes = 0U;
    udp_stream_data(relay, OwnedBytes());
}

std::shared_ptr<MuxForwardManager::Impl::UdpPeer> MuxForwardManager::Impl::udp_peer_for(
    const std::shared_ptr<UdpRelay>& relay,
    const std::string& peer
) {
    if (!relay || relay->closed) {
        return std::shared_ptr<UdpPeer>();
    }
    std::map<std::string, std::shared_ptr<UdpPeer>>::iterator found = relay->peers.find(peer);
    if (found != relay->peers.end()) {
        found->second->last_used = platform::monotonic_ms();
        return found->second;
    }

    const unsigned long limit = relay->entry ? relay->entry->max_udp_peers : 0UL;
    if (limit == 0UL) {
        return std::shared_ptr<UdpPeer>();
    }
    if (relay->peers.size() >= static_cast<std::size_t>(limit)) {
        auto oldest = relay->peers.begin();
        for (auto it = relay->peers.begin(); it != relay->peers.end(); ++it)
            if (it->second->last_used < oldest->second->last_used)
                oldest = it;
        if (options_.loop)
            options_.loop->remove(oldest->second->socket.get());
        relay->peers.erase(oldest);
    }

    const int family = relay->destination.family == 0 ? AF_INET : relay->destination.family;
    SOCKET raw = create_socket_cloexec(family, SOCK_DGRAM, IPPROTO_UDP);
    if (raw == INVALID_SOCKET) {
        report_forward_failure(
            relay->entry,
            relay->io_diagnostics,
            relay->stream_id,
            "UDP peer socket",
            socket_error_message("socket")
        );
        return std::shared_ptr<UdpPeer>();
    }
    if (!socket_set_nonblocking(raw, true)) {
        const auto failure = socket_error_message("setting UDP peer socket non-blocking");
        close_socket(raw);
        report_forward_failure(
            relay->entry,
            relay->io_diagnostics,
            relay->stream_id,
            "UDP peer socket",
            failure
        );
        return std::shared_ptr<UdpPeer>();
    }

    std::shared_ptr<UdpPeer> socket(new UdpPeer());
    socket->socket.reset(raw);
    socket->last_used = platform::monotonic_ms();
    relay->peers[peer] = socket;

    std::weak_ptr<Impl> weak = shared_from_this();
    const std::uint32_t stream_id = relay->stream_id;
    if (options_.loop == nullptr
        || !options_.loop->add(
            raw,
            source_can_advance(relay->pending_send.empty(), false, queued_bytes(stream_id))
                ? IO_READ
                : 0,
            [weak, stream_id, peer](const SocketReadyEvents&) {
                std::shared_ptr<Impl> self = weak.lock();
                if (self) {
                    self->udp_peer_ready(stream_id, peer);
                }
            }
        )) {
        report_forward_failure(
            relay->entry,
            relay->io_diagnostics,
            stream_id,
            "UDP peer socket",
            "event loop rejected the UDP peer socket"
        );
        if (options_.loop != nullptr) {
            options_.loop->remove(raw);
        }
        socket->socket.reset();
        relay->peers.erase(peer);
        return std::shared_ptr<UdpPeer>();
    }
    return socket;
}

void MuxForwardManager::Impl::udp_peer_ready(std::uint32_t stream_id, const std::string& peer) {
    const std::shared_ptr<UdpRelay> relay = find_udp_relay(stream_id);
    if (!relay || relay->closed || relay->entry->role == ForwardRole::Listen
        || !source_can_advance(relay->pending_send.empty(), false, queued_bytes(stream_id))) {
        return;
    }
    std::map<std::string, std::shared_ptr<UdpPeer>>::iterator it = relay->peers.find(peer);
    if (it == relay->peers.end() || !it->second->socket.valid()) {
        return;
    }
    const std::shared_ptr<UdpPeer> socket = it->second;

    char buffer[FORWARD_UDP_BUFFER];
    sockaddr_storage peer_address;
    std::memset(&peer_address, 0, sizeof(peer_address));
    socklen_t peer_len = sizeof(peer_address);
    const int received = recv_port_forward_datagram(
        socket->socket.get(),
        buffer,
        sizeof(buffer),
        reinterpret_cast<sockaddr*>(&peer_address),
        &peer_len
    );
    if (received < 0) {
        const int error = last_socket_error();
        if (would_block_error(error))
            return;
        if (!udp_peer_unreachable_receive_error(error))
            report_forward_failure(
                relay->entry,
                relay->io_diagnostics,
                stream_id,
                "UDP peer receive",
                socket_error_message("recvfrom", error)
            );
        if (options_.loop)
            options_.loop->remove(socket->socket.get());
        socket->socket.reset();
        relay->peers.erase(peer);
        return;
    }
    std::vector<std::uint8_t> data(
        reinterpret_cast<std::uint8_t*>(buffer),
        reinterpret_cast<std::uint8_t*>(buffer) + received
    );
    socket->last_used = platform::monotonic_ms();
    const auto sent = send_datagram(relay, peer, std::move(data));
    if (sent == MuxSendResult::Closed) {
        close_udp_relay(relay, true);
        return;
    }
    return;
}

void MuxForwardManager::Impl::close_udp_relay(
    const std::shared_ptr<UdpRelay>& relay,
    bool reset_mux
) {
    if (!relay || relay->closed) {
        return;
    }
    relay->closed = true;
    relay->pending_send.clear();
    const std::uint32_t stream_id = relay->stream_id;
    for (std::map<std::string, std::shared_ptr<UdpPeer>>::const_iterator it = relay->peers.begin();
         it != relay->peers.end();
         ++it) {
        if (it->second->socket.valid()) {
            if (options_.loop != nullptr) {
                options_.loop->remove(it->second->socket.get());
            }
            it->second->socket.reset();
        }
    }
    relay->peers.clear();
    relay->input->clear();
    relay->pending_datagrams.clear();
    relay->pending_bytes = 0U;
    relay->entry->udp.erase(stream_id);
    streams_.erase(stream_id);
    if (relay->entry->role == ForwardRole::Listen) {
        if (relay->entry->udp_socket.valid()) {
            if (options_.loop != nullptr) {
                options_.loop->remove(relay->entry->udp_socket.get());
            }
            relay->entry->udp_socket.reset();
        }
    }
    if (reset_mux) {
        reset_stream(stream_id);
    }
    if (relay->entry->role == ForwardRole::Listen
        && relay->entry->phase == ForwardEntry::Phase::Attached)
        retire_role(relay->entry, ForwardEntry::Retirement::Remove);
}

MuxForwardManager::MuxForwardManager(const Options& options) : impl_(new Impl(options)) {
}

bool MuxForwardManager::owns_stream(std::uint32_t stream_id) const {
    return impl_->owns_stream(stream_id);
}

MuxForwardManager::~MuxForwardManager() {
    if (impl_) {
        impl_->close();
    }
}

void MuxForwardManager::register_forward_async(
    const ForwardRegister& registration,
    const RegisterDone& done
) {
    impl_->register_forward_async(
        registration,
        [done](const remote_exec::wire::ForwardRegisterAck& result) {
            if (!done)
                return;
            try {
                done(result);
            } catch (...) {
                // The role's authoritative transition has already completed.
                // A failed result consumer cannot revise it or skip another
                // waiter attached to the same preparation.
                log_message(
                    LOG_ERROR,
                    "forward",
                    LogMessageBuilder("forward registration result notification failed")
                        .quoted_field("forward_id", result.forward_id)
                        .quoted_field("reason", exception_message(std::current_exception()))
                        .str()
                );
            }
        }
    );
}
void MuxForwardManager::cancel_registration(const std::string& id, ForwardRole role) {
    impl_->cancel_registration(id, role);
}
void MuxForwardManager::remove_forward_async(
    const std::string& id,
    const std::function<void()>& done
) {
    impl_->remove_forward_async(id, done);
}

void MuxForwardManager::remove_forward(const std::string& forward_id) {
    impl_->remove_forward(forward_id);
}

void MuxForwardManager::on_dial(
    std::uint32_t stream_id,
    const remote_exec::wire::ForwardDial& dial,
    std::shared_ptr<remote_exec::mux::ReceiveInput> input
) {
    impl_->on_dial(stream_id, dial, std::move(input));
}

void MuxForwardManager::on_stream_data(std::uint32_t stream_id, OwnedBytes data) {
    impl_->on_stream_data(stream_id, std::move(data));
}

void MuxForwardManager::on_stream_writable(std::uint32_t stream_id) {
    impl_->on_stream_writable(stream_id);
}

void MuxForwardManager::on_stream_closed(std::uint32_t stream_id) {
    impl_->on_stream_closed(stream_id);
}

void MuxForwardManager::on_stream_reset(std::uint32_t stream_id) {
    impl_->on_stream_reset(stream_id);
}

void MuxForwardManager::close() {
    impl_->close();
}

#include "mux/mux_forward.h"
#include "platform/platform_macro.h"
#include <mutex>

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
const int FORWARD_DATAGRAMS_PER_EVENT = 32;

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
          phase(Phase::Preparing), workers(0U) {}

    std::string forward_id;
    ForwardRole role;
    ForwardProtocol protocol;
    std::string connect_endpoint;
    std::string bound_endpoint;
    unsigned long max_streams;
    std::uint64_t max_forward_queued_bytes;
    unsigned long max_udp_peers;
    UniqueSocket listener;
    std::uint64_t next_stream_seq;
    enum class Phase { Preparing, Attached, Detaching, Removing };
    enum class Retirement : std::uint8_t { Detach, Remove };
    Phase phase;
    std::size_t workers;
    std::string broker_id;
    std::string listen_endpoint;
    std::unique_ptr<ForwardQuota> quota;
    std::shared_ptr<ForwardPreparation> preparation;
    std::map<std::uint32_t, std::shared_ptr<ForwardTcpRelay>> tcp;
    std::map<std::uint32_t, std::shared_ptr<ForwardUdpRelay>> udp;
    std::vector<std::function<void()>> retired;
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
};

struct ForwardUdpPeer {
    std::uint64_t last_used;
    UniqueSocket socket;
};

struct ForwardUdpRelay : ForwardStreamOwner {
    ForwardUdpRelay() : stream_id(0U), closed(false), pending_length(0U) {}

    std::shared_ptr<MuxForwardRole> entry;
    std::shared_ptr<MuxForwardRole> role_owner() const override { return entry; }
    std::uint32_t stream_id;
    SocketAddress destination;
    bool closed;
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    std::string pending_peer;
    std::uint32_t pending_length;
    std::map<std::string, std::shared_ptr<ForwardUdpPeer>> peers;
    ReconnectDiagnostics io_diagnostics;
};

struct ForwardPreparation {
    explicit ForwardPreparation(const ForwardRegister& value) : registration(value) {}
    ForwardRegister registration;
    std::string error;
    remote_exec::contract::RpcErrorCode error_code =
        remote_exec::contract::RpcErrorCode::PortBindFailed;
    remote_exec::wire::Optional<remote_exec::wire::SystemContext> error_system;
    MuxForwardManager::RegisterDone done;
    std::uint32_t request_id = 0U;
    UniqueSocket listener;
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
    REMOTE_EXEC_CPP_LOG(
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
        REMOTE_EXEC_CPP_LOG(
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
    std::lock_guard<std::mutex> lock(mutex_);
    const Key key(broker, registration.forward_id, registration.role == ForwardRole::Connect);
    if (stopping_) {
        *error = "forward registry is stopping";
        return {};
    }
    const auto found = entries_.find(key);
    const std::function<void(const std::function<void()>&)> release_unused =
        [](const std::function<void()>& done) { done(); };
    const auto attach = [&](Entry& entry) {
        const std::weak_ptr<MuxForwardRole> weak = entry.role;
        entry.remove = remove ? std::function<void(const std::function<void()>&)>(
                                    [weak, remove](const std::function<void()>& done) {
                                        if (const auto held = weak.lock())
                                            remove(held, done);
                                        else
                                            done();
                                    }
                                )
                              : release_unused;
        entry.detached_deadline = 0U;
        entry.role->phase = MuxForwardRole::Phase::Preparing;
        return entry.role;
    };
    if (found != entries_.end()) {
        auto& entry = found->second;
        if (entry.remove) {
            *error = "forward role is still attached or retiring";
            return {};
        }
        if (!entry.role->matches(registration)) {
            *error = "forward role is already registered with different settings";
            return {};
        }
        entry.role->listen_endpoint = registration.listen_endpoint;
        request_sweep();
        return attach(entry);
    }
    if (ownership_ && !ownership_->reserve_forward(broker, error)) {
        *quota_exhausted = true;
        return {};
    }
    Entry& entry = entries_[key];
    entry.role = std::make_shared<MuxForwardRole>();
    auto& role = *entry.role;
    role.broker_id = broker;
    role.forward_id = registration.forward_id;
    role.role = registration.role;
    role.protocol = registration.protocol;
    role.connect_endpoint = registration.connect_endpoint;
    role.listen_endpoint = registration.listen_endpoint;
    role.quota.reset(new ForwardQuota(ownership_, broker));
    return attach(entry);
}

void MuxForwardRegistry::detached(const std::shared_ptr<MuxForwardRole>& role) {
    std::lock_guard<std::mutex> lock(mutex_);
    const Key key(role->broker_id, role->forward_id, role->role == ForwardRole::Connect);
    const auto entry = entries_.find(key);
    if (entry == entries_.end() || entry->second.role != role || entry->second.removing) {
        role->listener.reset();
        role->quota.reset();
        if (entry != entries_.end() && entry->second.role == role)
            entries_.erase(entry);
        return;
    }
    const auto now = platform::monotonic_ms();
    entry->second.detached_deadline =
        now + std::min(detached_retention_ms_, std::numeric_limits<std::uint64_t>::max() - now);
    entry->second.remove = {};
    request_sweep();
}

void MuxForwardRegistry::erase(const std::shared_ptr<MuxForwardRole>& role) {
    std::lock_guard<std::mutex> lock(mutex_);
    const Key key(role->broker_id, role->forward_id, role->role == ForwardRole::Connect);
    const auto it = entries_.find(key);
    role->listener.reset();
    role->quota.reset();
    if (it != entries_.end() && it->second.role == role)
        entries_.erase(it);
}

void MuxForwardRegistry::remove(
    const std::string& broker,
    const std::string& id,
    const std::function<void()>& done
) {
    std::vector<std::function<void(const std::function<void()>&)>> removers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const bool connect : {false, true}) {
            const auto it = entries_.find(Key(broker, id, connect));
            if (it == entries_.end())
                continue;
            auto& entry = it->second;
            if (entry.remove) {
                entry.removing = true;
                removers.push_back(entry.remove);
            } else {
                entry.role->listener.reset();
                entry.role->quota.reset();
                entries_.erase(it);
                request_sweep();
            }
        }
    }
    if (removers.empty()) {
        done();
        return;
    }
    if (removers.size() == 1U) {
        removers.front()(done);
        return;
    }
    const auto remaining = std::make_shared<std::atomic<std::size_t>>(removers.size());
    for (const auto& remove : removers)
        remove([remaining, done]() {
            if (remaining->fetch_sub(1U) == 1U)
                done();
        });
}

void MuxForwardRegistry::evict_owner(const std::string& owner_token) {
    std::vector<std::function<void(const std::function<void()>&)>> removers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.lower_bound(Key(owner_token, "", false));
             it != entries_.end() && std::get<0>(it->first) == owner_token;) {
            auto& entry = it->second;
            if (entry.remove) {
                entry.removing = true;
                removers.push_back(entry.remove);
                ++it;
            } else {
                entry.role->listener.reset();
                entry.role->quota.reset();
                it = entries_.erase(it);
            }
        }
        request_sweep();
    }
    for (const auto& remove : removers)
        remove([]() {});
}

void MuxForwardRegistry::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    sweep_timer_.cancel();
    for (const auto& item : entries_) {
        const auto& entry = item.second;
        if (!entry.remove) {
            entry.role->listener.reset();
            entry.role->quota.reset();
        }
    }
    entries_.clear();
}

void MuxForwardRegistry::schedule_sweep() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !loop_)
        return;
    sweep_timer_.cancel();
    std::uint64_t deadline = std::numeric_limits<std::uint64_t>::max();
    bool found = false;
    for (const auto& item : entries_) {
        const auto& entry = item.second;
        if (!entry.remove) {
            deadline = std::min(deadline, entry.detached_deadline);
            found = true;
        }
    }
    if (!found)
        return;
    const auto weak = self_;
    sweep_timer_ = loop_->add_timer(deadline, [weak](const EventLoop::TimerKey& fired) {
        if (const auto self = weak.lock())
            self->sweep_expired(fired);
    });
}

void MuxForwardRegistry::sweep_expired(const EventLoop::TimerKey& fired) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!sweep_timer_.consume(fired))
            return;
        expire_detached_locked(platform::monotonic_ms());
    }
    schedule_sweep();
}
void MuxForwardRegistry::expire_detached_locked(std::uint64_t now_ms) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto& entry = it->second;
        if (!entry.remove && now_ms >= entry.detached_deadline) {
            entry.role->listener.reset();
            entry.role->quota.reset();
            it = entries_.erase(it);
        } else
            ++it;
    }
}
#ifdef REMOTE_EXEC_CPP_TESTING
void MuxForwardRegistry::expire_detached_for_testing(std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_detached_locked(now_ms);
}
#endif

namespace {
remote_exec::wire::ForwardRegisterAck registration_ack(
    const ForwardRegister& registration,
    bool ok,
    const std::string& bound,
    const std::string& error,
    remote_exec::contract::RpcErrorCode code,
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
    const auto code_to_send =
        quota ? remote_exec::contract::RpcErrorCode::ForwardLimitExceeded : code;
    const auto spec = remote_exec::contract::error_spec(code_to_send);
    ack.error.has = true;
    ack.error.value.kind = remote_exec::contract::error_kind_name(spec->kind);
    ack.error.value.code = spec->wire;
    if (!error.empty())
        REMOTE_EXEC_CPP_LOG(LOG_DEBUG, "forward", error);
    ack.error.value.retryable = spec->retryable;
    ack.error.value.system = system;
    if (system.has && system.value.os_code.has) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
        const char* native_domain = "winsock";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
        const char* native_domain = "errno";
#endif
        ack.error.value.details.set(
            "native_error_domain",
            remote_exec::id_tlv::ExtensionValue::string(native_domain)
        );
    }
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

    void install_role(const std::shared_ptr<ForwardEntry>& role);
    void register_forward_async(
        const ForwardRegister& registration,
        const RegisterDone& done,
        std::uint32_t request_id
    );
    void finish_registration(const std::shared_ptr<ForwardEntry>& role);
    void finish_retirement(const std::shared_ptr<ForwardEntry>& role);
    void retire_role(const std::shared_ptr<ForwardEntry>& role, ForwardEntry::Retirement reason);
    bool owns_stream(std::uint32_t stream_id) const;
    void cancel_registration(
        const std::string& forward_id,
        ForwardRole role,
        std::uint32_t request_id
    );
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

    void install_tcp_listener(const std::shared_ptr<ForwardEntry>& entry);
    void install_udp_listener(const std::shared_ptr<ForwardEntry>& entry);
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
    const bool udp = relay->role_owner()->protocol == ForwardProtocol::Udp;
    const auto result = drain_pending(relay->pending_send, [&](OwnedBytes& bytes, bool finish) {
        if (udp && !queued_within_limit(stream_id, bytes.size()))
            return MuxSendResult::Backpressured;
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
    const int interest = relay->pending_send.empty() ? IO_READ : 0;
    if (relay->entry->role == ForwardRole::Listen && relay->entry->listener.valid())
        options_.loop->set_interest(relay->entry->listener.get(), interest);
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
    remote_exec::wire::DatagramHeader header;
    header.peer = peer;
    header.length = static_cast<std::uint32_t>(data.size());
    auto packet = mux_session_detail::EncodedMessage::datagram_envelopes(
        header,
        std::move(data),
        protocol_minor_
    );
    if (packet.size() > relay->entry->max_forward_queued_bytes)
        return MuxSendResult::Accepted;
    relay->pending_send.push_back({std::move(packet), false});
    return flush_send(relay->stream_id, relay);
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

void MuxForwardManager::Impl::install_role(const std::shared_ptr<ForwardEntry>& role) {
    role->max_streams = options_.limits ? options_.limits->max_active_tcp_streams : 1UL;
    role->max_forward_queued_bytes =
        options_.limits ? options_.limits->max_tunnel_queued_bytes : 0UL;
    role->max_udp_peers = options_.limits ? options_.limits->max_udp_binds : 0UL;
    if (role->protocol == ForwardProtocol::Udp
        && (!mux_session_detail::message_allowed(MessageKind::DatagramHeader, protocol_minor_)
            || !mux_session_detail::message_allowed(MessageKind::RawData, protocol_minor_)))
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::ForwardUnsupported,
            "UDP forwarding requires datagram messages"
        );
    if (role->role == ForwardRole::Connect) {
        if (role->connect_endpoint.empty())
            throw PortForwardError(
                remote_exec::contract::RpcErrorCode::BadRequest,
                "connect endpoint must not be empty"
            );
    } else if (role->protocol == ForwardProtocol::Tcp) {
        install_tcp_listener(role);
    } else {
        install_udp_listener(role);
    }
    role->phase = ForwardEntry::Phase::Attached;
}

void MuxForwardManager::Impl::register_forward_async(
    const ForwardRegister& registration,
    const RegisterDone& done,
    std::uint32_t request_id
) {
    const auto key =
        std::make_pair(registration.forward_id, registration.role == ForwardRole::Connect);
    const auto existing = forwards_.find(key);
    if (existing != forwards_.end()) {
        const auto role = existing->second;
        if (role->matches(registration)) {
            if (role->phase == ForwardEntry::Phase::Attached) {
                if (role->role == ForwardRole::Listen && role->protocol == ForwardProtocol::Udp
                    && role->udp.empty()) {
                    role->phase = ForwardEntry::Phase::Preparing;
                    role->preparation = std::make_shared<PendingRegistration>(registration);
                    role->preparation->done = done;
                    role->preparation->request_id = request_id;
                    finish_registration(role);
                    return;
                }
                done(registration_ack(
                    registration,
                    true,
                    role->bound_endpoint,
                    "",
                    remote_exec::contract::RpcErrorCode::PortBindFailed,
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
            remote_exec::contract::RpcErrorCode::ForwardAlreadyAttached,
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
            remote_exec::contract::RpcErrorCode::DaemonUnavailable,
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
            remote_exec::contract::RpcErrorCode::ForwardAlreadyAttached,
            quota,
            remote_exec::wire::Optional<remote_exec::wire::SystemContext>()
        ));
        return;
    }
    forwards_[key] = role;
    role->preparation = std::make_shared<PendingRegistration>(registration);
    role->preparation->done = done;
    role->preparation->request_id = request_id;
    if (registration.role == ForwardRole::Connect || role->listener.valid()) {
        finish_registration(role);
        return;
    }
    const auto self = shared_from_this();
    EventLoop* loop = options_.loop;
    ++role->workers;
    const auto work = role->preparation;
    const bool posted = options_.pool && loop && options_.pool->post([self, role, work, loop]() {
        try {
            const auto protocol =
                work->registration.protocol == ForwardProtocol::Tcp ? "tcp" : "udp";
            UniqueSocket socket(bind_port_forward_socket(
                normalize_port_forward_endpoint(work->registration.listen_endpoint),
                protocol
            ));
            set_socket_nonblocking(socket.get(), true);
            work->bound_endpoint = socket_local_endpoint(socket.get());
            work->listener = std::move(socket);
        } catch (const PortForwardError& error) {
            work->error = exception_message(std::current_exception());
            work->error_code = error.code();
            work->error_system = error.system();
        } catch (...) {
            work->error = exception_message(std::current_exception());
            work->error_code = remote_exec::contract::RpcErrorCode::Internal;
        }
        loop->post([self, role]() {
            --role->workers;
            self->finish_registration(role);
        });
    });
    if (!posted) {
        --role->workers;
        role->preparation->error = "forward preparation worker queue is full";
        role->preparation->error_code = remote_exec::contract::RpcErrorCode::DaemonBusy;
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
        if (!work->bound_endpoint.empty())
            role->bound_endpoint = work->bound_endpoint;
    }
    work->listener.reset();
    bool ok = false;
    std::string error = work->error;
    auto code = work->error_code;
    auto system = work->error_system;
    if (!closed_ && role->phase == ForwardEntry::Phase::Preparing && error.empty()) {
        try {
            install_role(role);
            ok = true;
        } catch (const PortForwardError& failure) {
            error = exception_message(std::current_exception());
            code = failure.code();
            system = failure.system();
        } catch (...) {
            error = exception_message(std::current_exception());
            code = remote_exec::contract::RpcErrorCode::Internal;
        }
    }
    if (!ok && error.empty()) {
        error = "forward registration was cancelled";
        code = remote_exec::contract::RpcErrorCode::DaemonUnavailable;
    }
    if (!ok && code == remote_exec::contract::RpcErrorCode::Internal)
        REMOTE_EXEC_CPP_LOG(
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
    role->preparation.reset();
    if (!ok)
        retire_role(role, ForwardEntry::Retirement::Remove);
    work->done(
        registration_ack(work->registration, ok, role->bound_endpoint, error, code, false, system)
    );
}

void MuxForwardManager::Impl::cancel_registration(
    const std::string& id,
    ForwardRole role,
    std::uint32_t request_id
) {
    const auto found = forwards_.find(std::make_pair(id, role == ForwardRole::Connect));
    if (found != forwards_.end() && found->second->phase == ForwardEntry::Phase::Preparing
        && found->second->preparation->request_id == request_id) {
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
                REMOTE_EXEC_CPP_LOG(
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
    if (reason == ForwardEntry::Retirement::Remove)
        role->phase = ForwardEntry::Phase::Removing;
    else if (role->phase != ForwardEntry::Phase::Removing)
        role->phase = ForwardEntry::Phase::Detaching;
    if (role->protocol == ForwardProtocol::Tcp && role->listener.valid() && options_.loop)
        options_.loop->remove(role->listener.get());
    std::vector<std::shared_ptr<TcpRelay>> tcp;
    for (const auto& item : role->tcp)
        tcp.push_back(item.second);
    for (const auto& relay : tcp)
        close_tcp_relay(relay, true);
    std::vector<std::shared_ptr<UdpRelay>> udp;
    for (const auto& item : role->udp)
        udp.push_back(item.second);
    for (const auto& relay : udp)
        close_udp_relay(relay, true);
    finish_retirement(role);
}
void MuxForwardManager::Impl::finish_retirement(const std::shared_ptr<ForwardEntry>& role) {
    if ((role->phase != ForwardEntry::Phase::Removing
         && role->phase != ForwardEntry::Phase::Detaching)
        || role->workers || role->preparation)
        return;
    const auto callbacks = std::move(role->retired);
    role->retired.clear();
    const auto key = std::make_pair(role->forward_id, role->role == ForwardRole::Connect);
    const auto found = forwards_.find(key);
    if (found != forwards_.end() && found->second == role)
        forwards_.erase(found);
    if (role->phase == ForwardEntry::Phase::Detaching && role->listener.valid())
        registry->detached(role);
    else
        registry->erase(role);
    for (const auto& callback : callbacks)
        callback();
}

void MuxForwardManager::Impl::install_tcp_listener(const std::shared_ptr<ForwardEntry>& entry) {
    const std::weak_ptr<Impl> weak = shared_from_this();
    if (!entry->listener.valid() || !options_.loop
        || !options_.loop
                ->add(entry->listener.get(), IO_READ, [weak, entry](const SocketReadyEvents&) {
                    if (const auto self = weak.lock())
                        self->accept_ready(entry);
                }))
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::PortBindFailed,
            "unable to watch TCP listener"
        );
}

void MuxForwardManager::Impl::install_udp_listener(const std::shared_ptr<ForwardEntry>& entry) {
    std::uint32_t stream_id = 0U;
    if (!entry->listener.valid() || !options_.open_stream || !options_.open_stream(&stream_id))
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::PortBindFailed,
            "unable to open UDP forward stream"
        );
    const auto raw = entry->listener.get();
    std::shared_ptr<UdpRelay> relay = std::make_shared<UdpRelay>();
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
    if (send_envelope(stream_id, relay, std::move(message), false) == MuxSendResult::Closed)
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::PortBindFailed,
            "unable to send UDP forward accept"
        );

    std::weak_ptr<Impl> weak = shared_from_this();
    if (options_.loop == nullptr
        || !options_.loop->add(
            raw,
            relay->pending_send.empty() ? IO_READ : 0,
            [weak, stream_id](const SocketReadyEvents& events) {
                std::shared_ptr<Impl> self = weak.lock();
                if (self) {
                    self->udp_events(stream_id, events);
                }
            }
        )) {
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::PortBindFailed,
            "unable to watch UDP listener"
        );
    }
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

        std::shared_ptr<TcpRelay> relay = std::make_shared<TcpRelay>();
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
        if (shutdown_port_forward_send(relay->socket->native_fd()) != 0) {
            const int error = last_socket_error();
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

    std::shared_ptr<TcpRelay> relay = std::make_shared<TcpRelay>();
    relay->entry = entry;
    relay->stream_id = stream_id;
    relay->input = std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
    entry->tcp[stream_id] = relay;
    streams_[stream_id] = relay;

    std::shared_ptr<UniqueSocket> holder = std::make_shared<UniqueSocket>();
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
    roles.reserve(forwards_.size());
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
    if (!relay || relay->closed || relay->entry->role != ForwardRole::Listen
        || !relay->entry->listener.valid() || !relay->pending_send.empty()) {
        return;
    }
    char buffer[FORWARD_UDP_BUFFER];
    for (int i = 0; i < FORWARD_DATAGRAMS_PER_EVENT; ++i) {
        sockaddr_storage peer_address;
        std::memset(&peer_address, 0, sizeof(peer_address));
        socklen_t peer_len = sizeof(peer_address);
        const int received = recv_port_forward_datagram(
            relay->entry->listener.get(),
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
        if (sent == MuxSendResult::Backpressured) {
            udp_update_interest(relay);
            return;
        }
    }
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
    if (relay->entry->role == ForwardRole::Connect && relay->destination.family == 0)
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
    if (!relay || relay->closed || !relay->entry) {
        return;
    }
    data.make_contiguous();
    const auto view = data.front();
    if (relay->entry->role == ForwardRole::Listen) {
        if (!relay->entry->listener.valid()) {
            return;
        }
        try {
            const SocketAddress address = parse_port_forward_peer(peer);
            const char* payload = data.empty() ? "" : reinterpret_cast<const char*>(view.data);
            const int sent = send_port_forward_datagram(
                relay->entry->listener.get(),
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
    std::shared_ptr<UdpRelay> relay = std::make_shared<UdpRelay>();
    relay->entry = entry;
    relay->stream_id = stream_id;
    relay->input = std::make_shared<remote_exec::mux::ReceiveInput>(stream_id, options_.consume);
    entry->udp[stream_id] = relay;
    streams_[stream_id] = relay;

    std::shared_ptr<SocketAddress> destination = std::make_shared<SocketAddress>();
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

    std::shared_ptr<UdpPeer> socket = std::make_shared<UdpPeer>();
    socket->socket.reset(raw);
    socket->last_used = platform::monotonic_ms();
    relay->peers[peer] = socket;

    std::weak_ptr<Impl> weak = shared_from_this();
    const std::uint32_t stream_id = relay->stream_id;
    if (options_.loop == nullptr
        || !options_.loop->add(
            raw,
            relay->pending_send.empty() ? IO_READ : 0,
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
        || !relay->pending_send.empty()) {
        return;
    }
    std::map<std::string, std::shared_ptr<UdpPeer>>::iterator it = relay->peers.find(peer);
    if (it == relay->peers.end() || !it->second->socket.valid()) {
        return;
    }
    const std::shared_ptr<UdpPeer> socket = it->second;

    char buffer[FORWARD_UDP_BUFFER];
    for (int i = 0; i < FORWARD_DATAGRAMS_PER_EVENT; ++i) {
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
        if (sent == MuxSendResult::Backpressured) {
            udp_update_interest(relay);
            return;
        }
    }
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
    relay->entry->udp.erase(stream_id);
    streams_.erase(stream_id);
    if (relay->entry->role == ForwardRole::Listen && relay->entry->listener.valid()
        && options_.loop)
        options_.loop->remove(relay->entry->listener.get());
    if (reset_mux) {
        reset_stream(stream_id);
    }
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
    const RegisterDone& done,
    std::uint32_t request_id
) {
    impl_->register_forward_async(
        registration,
        [done](const remote_exec::wire::ForwardRegisterAck& result) {
            if (!done)
                return;
            try {
                done(result);
            } catch (...) {
                // The role transition precedes delivery of its reply.
                REMOTE_EXEC_CPP_LOG(
                    LOG_ERROR,
                    "forward",
                    LogMessageBuilder("forward registration result notification failed")
                        .quoted_field("forward_id", result.forward_id)
                        .quoted_field("reason", exception_message(std::current_exception()))
                        .str()
                );
            }
        },
        request_id
    );
}
void MuxForwardManager::cancel_registration(
    const std::string& id,
    ForwardRole role,
    std::uint32_t request_id
) {
    impl_->cancel_registration(id, role, request_id);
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

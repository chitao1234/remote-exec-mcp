#include "mux/mux_forward.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/json_value.h"
#include "core/logging.h"
#include "core/stream.h"
#include "generated/contract.h"
#include "generated/wire_codecs.h"
#include "mux/envelope.h"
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
const int FORWARD_READS_PER_EVENT = 4;
const int FORWARD_ACCEPTS_PER_EVENT = 32;
const int FORWARD_DATAGRAMS_PER_EVENT = 32;

std::vector<std::uint8_t> string_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

std::string bytes_string(const std::vector<std::uint8_t>& value) {
    return std::string(value.begin(), value.end());
}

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

MuxForwardRegistry::MuxForwardRegistry(
    const std::shared_ptr<MuxOwnership>& ownership,
    EventLoop* loop,
    std::uint64_t grace_ms
)
    : ownership_(ownership), loop_(loop), grace_ms_(grace_ms),
      sweep_interval_ms_(std::max<std::uint64_t>(1U, std::min<std::uint64_t>(grace_ms, 1000U))),
      self_(), mutex_(), entries_(), sweep_timer_(0U), stopping_(false) {
}

MuxForwardRegistry::~MuxForwardRegistry() {
    shutdown();
}

void MuxForwardRegistry::set_self(const std::weak_ptr<MuxForwardRegistry>& self) {
    self_ = self;
    if (loop_ == nullptr) {
        return;
    }
    const std::weak_ptr<MuxForwardRegistry> weak = self_;
    loop_->post([weak]() {
        const std::shared_ptr<MuxForwardRegistry> registry = weak.lock();
        if (registry) {
            registry->schedule_sweep();
        }
    });
}

bool MuxForwardRegistry::take(
    const std::string& broker_id,
    const std::string& forward_id,
    bool is_connect,
    const std::string& protocol,
    const std::string& connect_endpoint,
    Retained* out
) {
    BasicLockGuard lock(mutex_);
    const Key key(broker_id, forward_id, is_connect);
    const std::map<Key, Entry>::iterator it = entries_.find(key);
    if (it == entries_.end()) {
        return false;
    }
    if (it->second.retained.protocol != protocol
        || it->second.retained.connect_endpoint != connect_endpoint) {
        Entry entry = std::move(it->second);
        entries_.erase(it);
        close_entry(entry);
        return false;
    }
    Entry entry = std::move(it->second);
    entries_.erase(it);
    if (out != nullptr) {
        *out = std::move(entry.retained);
    } else {
        close_entry(entry);
    }
    return true;
}

void MuxForwardRegistry::retain(
    const std::string& broker_id,
    const std::string& forward_id,
    bool is_connect,
    Retained&& value
) {
    BasicLockGuard lock(mutex_);
    const Key key(broker_id, forward_id, is_connect);
    const std::map<Key, Entry>::iterator existing = entries_.find(key);
    if (existing != entries_.end()) {
        close_entry(existing->second);
        entries_.erase(existing);
    }
    Entry entry;
    entry.retained = std::move(value);
    entry.detached_at_ms = platform::monotonic_ms();
    entries_.insert(std::make_pair(key, std::move(entry)));
}

void MuxForwardRegistry::remove(
    const std::string& broker_id,
    const std::string& forward_id,
    bool is_connect
) {
    BasicLockGuard lock(mutex_);
    const Key key(broker_id, forward_id, is_connect);
    const std::map<Key, Entry>::iterator it = entries_.find(key);
    if (it == entries_.end()) {
        return;
    }
    Entry entry = std::move(it->second);
    entries_.erase(it);
    close_entry(entry);
}

void MuxForwardRegistry::shutdown() {
    std::vector<Entry> entries;
    {
        BasicLockGuard lock(mutex_);
        stopping_ = true;
        if (loop_ != nullptr && sweep_timer_ != 0U) {
            loop_->cancel_timer(sweep_timer_);
            sweep_timer_ = 0U;
        }
        for (std::map<Key, Entry>::iterator it = entries_.begin(); it != entries_.end(); ++it) {
            entries.push_back(std::move(it->second));
        }
        entries_.clear();
    }
    for (std::size_t i = 0U; i < entries.size(); ++i) {
        close_entry(entries[i]);
    }
}

void MuxForwardRegistry::schedule_sweep() {
    if (loop_ == nullptr) {
        return;
    }
    BasicLockGuard lock(mutex_);
    if (stopping_) {
        return;
    }
    if (sweep_timer_ != 0U) {
        loop_->cancel_timer(sweep_timer_);
        sweep_timer_ = 0U;
    }
    const std::weak_ptr<MuxForwardRegistry> weak = self_;
    sweep_timer_ = loop_->add_timer(platform::monotonic_ms() + sweep_interval_ms_, [weak]() {
        const std::shared_ptr<MuxForwardRegistry> registry = weak.lock();
        if (registry) {
            registry->sweep_expired();
        }
    });
}

void MuxForwardRegistry::sweep_expired() {
    {
        BasicLockGuard lock(mutex_);
        sweep_timer_ = 0U;
    }
    std::vector<Entry> expired;
    {
        BasicLockGuard lock(mutex_);
        const std::uint64_t now = platform::monotonic_ms();
        for (std::map<Key, Entry>::iterator it = entries_.begin(); it != entries_.end();) {
            const std::uint64_t detached_at = it->second.detached_at_ms;
            if (now >= detached_at && now - detached_at >= grace_ms_) {
                expired.push_back(std::move(it->second));
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (std::size_t i = 0U; i < expired.size(); ++i) {
        close_entry(expired[i]);
    }
    schedule_sweep();
}

void MuxForwardRegistry::close_entry(Entry& entry) {
    entry.retained.socket.reset();
    entry.retained.udp_socket.reset();
    if (ownership_ && !entry.retained.broker_id.empty()) {
        ownership_->release_forward(entry.retained.broker_id);
    }
    entry.retained.broker_id.clear();
}

namespace {
remote_exec::wire::ForwardRegisterAck registration_ack(
    const ForwardRegister& registration,
    bool ok,
    const std::string& bound,
    const std::string& error,
    const std::string& code,
    bool quota,
    const Json& details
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
    if (quota)
        ack.error.value.details = Json{{"limit", "broker"}, {"resource", "forward_streams"}};
    else if (!details.is_null())
        ack.error.value.details = details;
    return ack;
}
} // namespace

struct MuxForwardManager::Impl : public std::enable_shared_from_this<MuxForwardManager::Impl> {
    struct ForwardEntry {
        ForwardEntry()
            : role(ForwardRole::Listen), protocol(ForwardProtocol::Tcp), max_streams(1U),
              max_forward_queued_bytes(0U), max_udp_peers(0U), udp_stream_id(0U),
              next_stream_seq(1U), active_streams(0U), udp_bound(false), removed(false),
              reserved(false) {}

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
        std::uint32_t udp_stream_id;
        std::uint64_t next_stream_seq;
        unsigned long active_streams;
        bool udp_bound;
        bool removed;
        bool reserved;
    };

    struct TcpRelay {
        TcpRelay()
            : stream_id(0U), to_socket_offset(0U), socket_read_eof(false), mux_eof(false),
              send_shutdown(false), socket_ready(false), closed(false) {}

        std::shared_ptr<ForwardEntry> entry;
        std::uint32_t stream_id;
        std::shared_ptr<Stream> socket;
        std::vector<std::uint8_t> to_socket;
        std::size_t to_socket_offset;
        bool socket_read_eof;
        bool mux_eof;
        bool send_shutdown;
        bool socket_ready;
        bool closed;
    };

    struct UdpPeer {
        UdpPeer() : closed(false) {}
        UniqueSocket socket;
        bool closed;
    };

    struct UdpRelay {
        UdpRelay()
            : stream_id(0U), listen(false), destination_ready(false), closed(false),
              pending_length(0U), pending_bytes(0U) {}

        std::shared_ptr<ForwardEntry> entry;
        std::uint32_t stream_id;
        bool listen;
        SocketAddress destination;
        bool destination_ready;
        bool closed;
        std::vector<std::uint8_t> input;
        std::string pending_peer;
        std::uint32_t pending_length;
        std::deque<std::pair<std::string, std::vector<std::uint8_t>>> pending_datagrams;
        std::size_t pending_bytes;
        std::map<std::string, std::shared_ptr<UdpPeer>> peers;
    };

    struct PendingRegistration {
        PendingRegistration(
            const ForwardRegister& value,
            const std::string& principal,
            const std::shared_ptr<MuxOwnership>& quota
        )
            : registration(value), broker(principal), ownership(quota), reserved(false),
              cancelled(false), retained(), error(), error_code(), error_details(), callbacks(),
              removed() {}
        ~PendingRegistration() { release(); }
        void release() {
            retained.socket.reset();
            retained.udp_socket.reset();
            if (reserved && ownership)
                ownership->release_forward(broker);
            reserved = false;
        }
        ForwardRegister registration;
        std::string broker;
        std::shared_ptr<MuxOwnership> ownership;
        bool reserved;
        bool cancelled;
        MuxForwardRegistry::Retained retained;
        std::string error;
        std::string error_code;
        Json error_details;
        std::vector<RegisterDone> callbacks;
        std::vector<std::function<void()>> removed;
    };

    explicit Impl(const Options& value);
    ~Impl();

    bool register_forward(
        const ForwardRegister& registration,
        std::string* error,
        std::string* endpoint,
        bool* quota_exhausted,
        std::string* error_code,
        Json* error_details,
        MuxForwardRegistry::Retained* prepared = nullptr
    );
    void register_forward_async(const ForwardRegister& registration, const RegisterDone& done);
    void finish_registration(const std::shared_ptr<PendingRegistration>& pending);
    void cancel_registration(const std::string& forward_id, ForwardRole role);
    void remove_forward_async(const std::string& forward_id, const std::function<void()>& done);
    void remove_forward(const std::string& forward_id);
    void remove_entry(const std::shared_ptr<ForwardEntry>& entry);
    void on_dial(std::uint32_t stream_id, const ForwardDial& dial);
    void on_stream_data(std::uint32_t stream_id, const std::vector<std::uint8_t>& data);
    void on_stream_closed(std::uint32_t stream_id);
    void on_stream_reset(std::uint32_t stream_id);
    void close();

    bool send_bytes(std::uint32_t stream_id, const std::vector<std::uint8_t>& bytes, bool finish);
    bool send_envelope(
        std::uint32_t stream_id,
        MessageKind kind,
        const std::string& body,
        bool finish
    );
    bool send_datagram(
        std::uint32_t stream_id,
        const std::string& peer,
        const std::vector<std::uint8_t>& data
    );
    std::size_t queued_bytes(std::uint32_t stream_id) const;
    bool queued_within_limit(std::uint32_t stream_id, std::size_t extra) const;
    void reset_stream(std::uint32_t stream_id);
    void forget_stream(std::uint32_t stream_id);

    void accept_ready(const std::shared_ptr<ForwardEntry>& entry);
    void tcp_events(std::uint32_t stream_id, int bits);
    void tcp_socket_readable(const std::shared_ptr<TcpRelay>& relay);
    void tcp_mux_data(
        const std::shared_ptr<TcpRelay>& relay,
        const std::vector<std::uint8_t>& data
    );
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
        const std::shared_ptr<UniqueSocket>& socket
    );

    bool register_tcp_listener(
        const std::shared_ptr<ForwardEntry>& entry,
        const std::string& endpoint,
        UniqueSocket reused_socket,
        const std::string& reused_endpoint,
        std::string* error,
        std::string* bound_endpoint,
        std::string* error_code,
        Json* error_details
    );
    bool register_udp_listener(
        const std::shared_ptr<ForwardEntry>& entry,
        const std::string& endpoint,
        UniqueSocket reused_socket,
        const std::string& reused_endpoint,
        std::string* error,
        std::string* bound_endpoint,
        std::string* error_code,
        Json* error_details
    );
    void udp_listen_ready(std::uint32_t stream_id);
    void udp_events(std::uint32_t stream_id, int bits);
    void udp_stream_data(
        const std::shared_ptr<UdpRelay>& relay,
        const std::vector<std::uint8_t>& data
    );
    void udp_handle_datagram(
        const std::shared_ptr<UdpRelay>& relay,
        const std::string& peer,
        const std::vector<std::uint8_t>& data
    );
    void begin_udp_connect(const std::shared_ptr<ForwardEntry>& entry, std::uint32_t stream_id);
    void finish_udp_resolve(
        const std::shared_ptr<UdpRelay>& relay,
        const std::shared_ptr<SocketAddress>& destination,
        bool resolved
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
    std::string broker_id;
    std::shared_ptr<MuxOwnership> ownership;
    std::map<std::pair<std::string, bool>, std::shared_ptr<ForwardEntry>> forwards_;
    std::map<std::pair<std::string, bool>, std::shared_ptr<PendingRegistration>> preparing_;
    std::map<std::uint32_t, std::shared_ptr<TcpRelay>> tcp_relays_;
    std::map<std::uint32_t, std::shared_ptr<UdpRelay>> udp_relays_;
    std::shared_ptr<MuxForwardRegistry> registry;
};

MuxForwardManager::Options::Options()
    : limits(nullptr), loop(nullptr), pool(nullptr), open_stream(), send(), reset(), queued_bytes(),
      mark_raw(), forget_raw() {
}

MuxForwardManager::Impl::Impl(const Options& value)
    : options_(value), closed_(false), broker_id(), ownership(), forwards_(), tcp_relays_(),
      udp_relays_(), registry(value.registry) {
}

MuxForwardManager::Impl::~Impl() {
    close();
}

bool MuxForwardManager::Impl::send_bytes(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& bytes,
    bool finish
) {
    if (closed_ || !options_.send) {
        return false;
    }
    options_.send(stream_id, bytes, finish);
    return true;
}

bool MuxForwardManager::Impl::send_envelope(
    std::uint32_t stream_id,
    MessageKind kind,
    const std::string& body,
    bool finish
) {
    const std::vector<std::uint8_t> encoded =
        remote_exec::mux::encode_envelope(kind, string_bytes(body));
    if (encoded.empty()) {
        reset_stream(stream_id);
        return false;
    }
    return send_bytes(stream_id, encoded, finish);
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

void MuxForwardManager::Impl::forget_stream(std::uint32_t stream_id) {
    if (options_.forget_raw) {
        options_.forget_raw(stream_id);
    }
}

bool MuxForwardManager::Impl::send_datagram(
    std::uint32_t stream_id,
    const std::string& peer,
    const std::vector<std::uint8_t>& data
) {
    remote_exec::wire::DatagramHeader header;
    header.peer = peer;
    header.length = static_cast<std::uint32_t>(data.size());
    const Json json = remote_exec::wire::encode(header);
    std::vector<std::uint8_t> encoded_header =
        remote_exec::mux::encode_envelope(MessageKind::DatagramHeader, string_bytes(json.dump()));
    std::vector<std::uint8_t> encoded_data =
        remote_exec::mux::encode_envelope(MessageKind::RawData, data);
    if (encoded_header.empty() || encoded_data.empty()) {
        return false;
    }
    const std::size_t total = encoded_header.size() + encoded_data.size();
    if (!queued_within_limit(stream_id, total)) {
        reset_stream(stream_id);
        close_udp_relay(find_udp_relay(stream_id), false);
        return false;
    }
    encoded_header.insert(encoded_header.end(), encoded_data.begin(), encoded_data.end());
    return send_bytes(stream_id, encoded_header, false);
}

void MuxForwardManager::set_owner(
    const std::string& broker_id,
    const std::shared_ptr<MuxOwnership>& ownership
) {
    impl_->broker_id = broker_id;
    impl_->ownership = ownership;
}

bool MuxForwardManager::Impl::register_forward(
    const ForwardRegister& registration,
    std::string* error,
    std::string* endpoint,
    bool* quota_exhausted,
    std::string* error_code,
    Json* error_details,
    MuxForwardRegistry::Retained* prepared
) {
    if (closed_) {
        if (error != nullptr) {
            *error = "mux connection is closed";
        }
        if (error_code != nullptr) {
            *error_code = "unavailable";
        }
        return false;
    }
    if (registration.forward_id.empty()) {
        if (error != nullptr) {
            *error = "forward id must not be empty";
        }
        if (error_code != nullptr) {
            *error_code = "bad_request";
        }
        return false;
    }
    const std::pair<std::string, bool> forward_key(
        registration.forward_id,
        registration.role == ForwardRole::Connect
    );
    const std::map<std::pair<std::string, bool>, std::shared_ptr<ForwardEntry>>::const_iterator
        existing = forwards_.find(forward_key);
    if (existing != forwards_.end()) {
        if (existing->second && existing->second->role == registration.role
            && existing->second->protocol == registration.protocol
            && existing->second->connect_endpoint == registration.connect_endpoint) {
            if (endpoint != nullptr) {
                *endpoint = existing->second->bound_endpoint;
            }
            return true;
        }
        if (error != nullptr) {
            *error = "forward role is already registered with different settings";
        }
        if (error_code != nullptr) {
            *error_code = "forward_already_attached";
        }
        return false;
    }
    MuxForwardRegistry::Retained retained;
    const bool udp = registration.protocol == ForwardProtocol::Udp;
    const std::string protocol_name = udp ? "udp" : "tcp";
    const bool reused = prepared != nullptr
                        || (options_.registry
                            && options_.registry->take(
                                broker_id,
                                registration.forward_id,
                                registration.role == ForwardRole::Connect,
                                protocol_name,
                                registration.connect_endpoint,
                                &retained
                            ));
    if (prepared)
        retained = std::move(*prepared);
    if (!reused && ownership && !ownership->reserve_forward(broker_id, error)) {
        if (quota_exhausted != nullptr) {
            *quota_exhausted = true;
        }
        return false;
    }

    std::shared_ptr<ForwardEntry> entry(new ForwardEntry());
    entry->forward_id = registration.forward_id;
    entry->role = registration.role;
    entry->protocol = registration.protocol;
    entry->connect_endpoint = registration.connect_endpoint;
    entry->max_streams = options_.limits != nullptr ? options_.limits->max_active_tcp_streams : 1UL;
    if (entry->max_streams == 0UL) {
        entry->max_streams = 1UL;
    }
    entry->max_forward_queued_bytes =
        options_.limits != nullptr ? options_.limits->max_tunnel_queued_bytes : 0UL;
    entry->max_udp_peers = options_.limits != nullptr ? options_.limits->max_udp_binds : 0UL;

    bool registered = true;
    try {
        if (registration.role == ForwardRole::Listen) {
            if (registration.protocol == ForwardProtocol::Tcp) {
                registered = register_tcp_listener(
                    entry,
                    registration.listen_endpoint,
                    reused ? std::move(retained.socket) : UniqueSocket(),
                    reused ? retained.bound_endpoint : std::string(),
                    error,
                    endpoint,
                    error_code,
                    error_details
                );
            } else {
                registered = register_udp_listener(
                    entry,
                    registration.listen_endpoint,
                    reused ? std::move(retained.udp_socket) : UniqueSocket(),
                    reused ? retained.bound_endpoint : std::string(),
                    error,
                    endpoint,
                    error_code,
                    error_details
                );
            }
        } else if (registration.connect_endpoint.empty()) {
            if (error != nullptr) {
                *error = "connect endpoint must not be empty";
            }
            if (error_code != nullptr) {
                *error_code = "bad_request";
            }
            registered = false;
        }
    } catch (const PortForwardError& ex) {
        if (error != nullptr) {
            *error = ex.what();
        }
        if (error_code != nullptr) {
            *error_code = ex.code();
        }
        if (error_details != nullptr) {
            *error_details = ex.details();
        }
        registered = false;
    } catch (const std::exception& ex) {
        if (error != nullptr) {
            *error = ex.what();
        }
        if (error_code != nullptr) {
            *error_code = "internal_error";
        }
        registered = false;
    }

    if (!registered) {
        if (error_code != nullptr && *error_code == "port_in_use") {
            log_message(LOG_WARN, "mux", "port forward bind conflict for broker " + broker_id);
        }
        if (ownership) {
            ownership->release_forward(broker_id);
        }
        return false;
    }
    entry->reserved = reused || ownership != nullptr;
    forwards_[forward_key] = entry;
    return true;
}

void MuxForwardManager::Impl::register_forward_async(
    const ForwardRegister& registration,
    const RegisterDone& done
) {
    const auto key =
        std::make_pair(registration.forward_id, registration.role == ForwardRole::Connect);
    const auto pending = preparing_.find(key);
    if (pending != preparing_.end()) {
        const auto held = pending->second;
        if (!held->cancelled && held->registration.protocol == registration.protocol
            && held->registration.connect_endpoint == registration.connect_endpoint
            && held->registration.listen_endpoint == registration.listen_endpoint) {
            held->callbacks.push_back(done);
        } else {
            done(registration_ack(
                registration,
                false,
                "",
                "forward registration is being removed",
                "forward_already_attached",
                false,
                Json()
            ));
        }
        return;
    }
    const auto existing = forwards_.find(key);
    if (existing != forwards_.end() && registration.role == ForwardRole::Listen
        && ((registration.protocol == ForwardProtocol::Udp && !existing->second->udp_bound)
            || (registration.protocol == ForwardProtocol::Tcp
                && !existing->second->listener.valid()))) {
        remove_entry(existing->second);
        forwards_.erase(existing);
    }
    if (closed_ || registration.forward_id.empty() || registration.role == ForwardRole::Connect
        || forwards_.find(key) != forwards_.end()) {
        std::string error, endpoint, code;
        Json details;
        bool quota = false;
        const bool ok = register_forward(registration, &error, &endpoint, &quota, &code, &details);
        done(registration_ack(registration, ok, endpoint, error, code, quota, details));
        return;
    }
    const auto work = std::make_shared<PendingRegistration>(registration, broker_id, ownership);
    work->callbacks.push_back(done);
    const std::string protocol = registration.protocol == ForwardProtocol::Tcp ? "tcp" : "udp";
    const bool reused = registry
                        && registry->take(
                            broker_id,
                            registration.forward_id,
                            false,
                            protocol,
                            registration.connect_endpoint,
                            &work->retained
                        );
    if (!reused && ownership && !ownership->reserve_forward(broker_id, &work->error)) {
        done(registration_ack(registration, false, "", work->error, "", true, Json()));
        return;
    }
    work->reserved = reused || ownership != nullptr;
    preparing_[key] = work;
    if (reused) {
        finish_registration(work);
        return;
    }
    const std::weak_ptr<Impl> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const bool posted =
        options_.pool && loop && options_.pool->post([work, weak, loop, protocol]() {
            try {
                const std::string endpoint =
                    normalize_port_forward_endpoint(work->registration.listen_endpoint);
                UniqueSocket bound(bind_port_forward_socket(endpoint, protocol.c_str()));
                set_socket_nonblocking(bound.get(), true);
                work->retained.bound_endpoint = socket_local_endpoint(bound.get());
                if (work->registration.protocol == ForwardProtocol::Tcp)
                    work->retained.socket = std::move(bound);
                else
                    work->retained.udp_socket = std::move(bound);
            } catch (const PortForwardError& error) {
                work->error = error.what();
                work->error_code = error.code();
                work->error_details = error.details();
            } catch (const std::exception& error) {
                work->error = error.what();
                work->error_code = "internal_error";
            }
            loop->post([work, weak]() {
                const auto self = weak.lock();
                if (self)
                    self->finish_registration(work);
            });
        });
    if (!posted) {
        work->error = "forward preparation worker queue is full";
        work->error_code = "busy";
        finish_registration(work);
    }
}

void MuxForwardManager::Impl::finish_registration(
    const std::shared_ptr<PendingRegistration>& work
) {
    const auto key = std::make_pair(
        work->registration.forward_id,
        work->registration.role == ForwardRole::Connect
    );
    const auto current = preparing_.find(key);
    const bool eligible =
        !closed_ && !work->cancelled && current != preparing_.end() && current->second == work;
    remote_exec::wire::ForwardRegisterAck ack;
    if (eligible && work->error.empty()) {
        std::string error, endpoint, code;
        Json details;
        bool quota = false;
        work->reserved = false; // register_forward consumes the socket and its reservation.
        const bool ok = register_forward(
            work->registration,
            &error,
            &endpoint,
            &quota,
            &code,
            &details,
            &work->retained
        );
        ack = registration_ack(work->registration, ok, endpoint, error, code, quota, details);
    } else {
        ack = registration_ack(
            work->registration,
            false,
            "",
            work->error.empty() ? "forward registration was cancelled" : work->error,
            work->error_code.empty() ? "unavailable" : work->error_code,
            false,
            work->error_details
        );
    }
    work->release();
    if (current != preparing_.end() && current->second == work)
        preparing_.erase(current);
    for (const auto& callback : work->callbacks)
        callback(ack);
    for (const auto& removed : work->removed)
        removed();
}

void MuxForwardManager::Impl::cancel_registration(const std::string& id, ForwardRole role) {
    const auto found = preparing_.find(std::make_pair(id, role == ForwardRole::Connect));
    if (found != preparing_.end())
        found->second->cancelled = true;
}

void MuxForwardManager::Impl::remove_forward_async(
    const std::string& id,
    const std::function<void()>& done
) {
    std::vector<std::shared_ptr<PendingRegistration>> waiting;
    for (const auto& item : preparing_) {
        if (item.first.first == id) {
            item.second->cancelled = true;
            waiting.push_back(item.second);
        }
    }
    remove_forward(id);
    if (waiting.empty()) {
        done();
        return;
    }
    const auto remaining = std::make_shared<std::size_t>(waiting.size());
    for (const auto& work : waiting) {
        work->removed.push_back([remaining, done]() {
            if (--*remaining == 0U)
                done();
        });
    }
}

bool MuxForwardManager::Impl::register_tcp_listener(
    const std::shared_ptr<ForwardEntry>& entry,
    const std::string& endpoint_value,
    UniqueSocket reused_socket,
    const std::string& reused_endpoint,
    std::string* error,
    std::string* bound_endpoint,
    std::string* error_code,
    Json* error_details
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
            *error = forward_error_message("opening tcp listener", endpoint, ex.what());
        }
        if (error_code != nullptr) {
            *error_code = ex.code();
        }
        if (error_details != nullptr) {
            *error_details = ex.details();
        }
        return false;
    } catch (const std::exception& ex) {
        if (raw != INVALID_SOCKET) {
            close_socket(raw);
        }
        if (error != nullptr) {
            *error = forward_error_message("opening tcp listener", endpoint, ex.what());
        }
        if (error_code != nullptr) {
            *error_code = "internal_error";
        }
        return false;
    }
    entry->listener.reset(raw);

    std::weak_ptr<Impl> weak = shared_from_this();
    if (options_.loop == nullptr || !options_.loop->add(raw, IO_READ, [weak, entry](int) {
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
                *error = forward_error_message("opening tcp listener", endpoint, ex.what());
            }
            if (error_code != nullptr) {
                *error_code = ex.code();
            }
            if (error_details != nullptr) {
                *error_details = ex.details();
            }
            return false;
        } catch (const std::exception& ex) {
            options_.loop->remove(raw);
            entry->listener.reset();
            if (error != nullptr) {
                *error = forward_error_message("opening tcp listener", endpoint, ex.what());
            }
            if (error_code != nullptr) {
                *error_code = "port_bind_failed";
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
    Json* error_details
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
            *error = forward_error_message("opening udp listener", endpoint, ex.what());
        }
        if (error_code != nullptr) {
            *error_code = ex.code();
        }
        if (error_details != nullptr) {
            *error_details = ex.details();
        }
        return false;
    } catch (const std::exception& ex) {
        if (raw != INVALID_SOCKET) {
            close_socket(raw);
        }
        if (error != nullptr) {
            *error = forward_error_message("opening udp listener", endpoint, ex.what());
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
            *error = forward_error_message("opening udp listener", endpoint, ex.what());
        }
        if (error_code != nullptr) {
            *error_code = ex.code();
        }
        if (error_details != nullptr) {
            *error_details = ex.details();
        }
        return false;
    } catch (const std::exception& ex) {
        close_socket(raw);
        if (error != nullptr) {
            *error = forward_error_message("opening udp listener", endpoint, ex.what());
        }
        if (error_code != nullptr) {
            *error_code = "port_bind_failed";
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
    entry->udp_stream_id = stream_id;
    entry->udp_bound = true;
    if (options_.mark_raw) {
        options_.mark_raw(stream_id);
    }

    remote_exec::wire::ForwardAccept accept;
    accept.forward_id = entry->forward_id;
    accept.stream_seq = 0U;
    accept.peer = std::string();
    const Json accept_json = remote_exec::wire::encode(accept);
    if (!send_envelope(stream_id, MessageKind::ForwardAccept, accept_json.dump(), false)) {
        entry->udp_socket.reset();
        entry->udp_stream_id = 0U;
        entry->udp_bound = false;
        forget_stream(stream_id);
        if (error != nullptr) {
            *error = forward_error_message(
                "opening udp listener",
                endpoint,
                "unable to send forward accept"
            );
        }
        return false;
    }
    if (closed_) {
        entry->udp_socket.reset();
        entry->udp_stream_id = 0U;
        entry->udp_bound = false;
        forget_stream(stream_id);
        if (error != nullptr) {
            *error =
                forward_error_message("opening udp listener", endpoint, "mux connection closed");
        }
        return false;
    }

    std::shared_ptr<UdpRelay> relay(new UdpRelay());
    relay->entry = entry;
    relay->stream_id = stream_id;
    relay->listen = true;
    udp_relays_[stream_id] = relay;

    std::weak_ptr<Impl> weak = shared_from_this();
    if (options_.loop == nullptr || !options_.loop->add(raw, IO_READ, [weak, stream_id](int bits) {
            std::shared_ptr<Impl> self = weak.lock();
            if (self) {
                self->udp_events(stream_id, bits);
            }
        })) {
        udp_relays_.erase(stream_id);
        entry->udp_socket.reset();
        entry->udp_bound = false;
        reset_stream(stream_id);
        forget_stream(stream_id);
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

void MuxForwardManager::Impl::remove_forward(const std::string& forward_id) {
    const std::pair<std::string, bool> keys[2] = {
        std::make_pair(forward_id, false),
        std::make_pair(forward_id, true),
    };
    for (std::size_t i = 0; i < 2; ++i) {
        if (registry) {
            registry->remove(broker_id, forward_id, keys[i].second);
        }
        std::map<std::pair<std::string, bool>, std::shared_ptr<ForwardEntry>>::iterator it =
            forwards_.find(keys[i]);
        if (it == forwards_.end()) {
            continue;
        }
        remove_entry(it->second);
        forwards_.erase(it);
    }
}

void MuxForwardManager::Impl::remove_entry(const std::shared_ptr<ForwardEntry>& entry) {
    entry->removed = true;
    if (registry) {
        registry->remove(broker_id, entry->forward_id, entry->role == ForwardRole::Connect);
    }
    if (entry->reserved && ownership) {
        ownership->release_forward(broker_id);
        entry->reserved = false;
    }

    if (entry->listener.valid()) {
        if (options_.loop != nullptr) {
            options_.loop->remove(entry->listener.get());
        }
        entry->listener.reset();
    }
    if (entry->udp_bound) {
        const std::uint32_t stream_id = entry->udp_stream_id;
        if (entry->udp_socket.valid()) {
            if (options_.loop != nullptr) {
                options_.loop->remove(entry->udp_socket.get());
            }
            entry->udp_socket.reset();
        }
        entry->udp_bound = false;
        entry->udp_stream_id = 0U;
        std::map<std::uint32_t, std::shared_ptr<UdpRelay>>::iterator relay =
            udp_relays_.find(stream_id);
        if (relay != udp_relays_.end()) {
            relay->second->closed = true;
            udp_relays_.erase(relay);
        }
        reset_stream(stream_id);
        forget_stream(stream_id);
    }
}

void MuxForwardManager::Impl::accept_ready(const std::shared_ptr<ForwardEntry>& entry) {
    if (closed_ || !entry || entry->removed || !entry->listener.valid()) {
        return;
    }
    for (int i = 0; i < FORWARD_ACCEPTS_PER_EVENT; ++i) {
        if (closed_ || entry->removed || !entry->listener.valid()) {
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
            return;
        }
        if (!socket_set_nonblocking(accepted, true)) {
            close_socket(accepted);
            continue;
        }
        if (entry->removed || entry->active_streams >= entry->max_streams) {
            close_socket(accepted);
            continue;
        }

        std::uint32_t stream_id = 0U;
        if (!options_.open_stream || !options_.open_stream(&stream_id)) {
            close_socket(accepted);
            continue;
        }
        if (closed_ || entry->removed) {
            close_socket(accepted);
            if (options_.reset) {
                options_.reset(stream_id);
            }
            if (options_.forget_raw) {
                options_.forget_raw(stream_id);
            }
            return;
        }
        if (options_.mark_raw) {
            options_.mark_raw(stream_id);
        }

        std::shared_ptr<TcpRelay> relay(new TcpRelay());
        relay->entry = entry;
        relay->stream_id = stream_id;
        relay->socket = make_socket_stream(UniqueSocket(accepted));
        relay->socket_ready = true;
        ++entry->active_streams;
        tcp_relays_[stream_id] = relay;

        std::weak_ptr<Impl> weak = shared_from_this();
        const SOCKET fd = relay->socket->native_fd();
        if (options_.loop == nullptr
            || !options_.loop->add(fd, IO_READ, [weak, stream_id](int bits) {
                   std::shared_ptr<Impl> self = weak.lock();
                   if (self) {
                       self->tcp_events(stream_id, bits);
                   }
               })) {
            relay->closed = true;
            tcp_relays_.erase(stream_id);
            relay->socket->close();
            reset_stream(stream_id);
            forget_stream(stream_id);
            if (entry->active_streams > 0UL) {
                --entry->active_streams;
            }
            continue;
        }

        remote_exec::wire::ForwardAccept accept;
        accept.forward_id = entry->forward_id;
        accept.stream_seq = entry->next_stream_seq++;
        accept.peer =
            printable_port_forward_endpoint(reinterpret_cast<sockaddr*>(&peer_address), peer_len);
        const Json accept_json = remote_exec::wire::encode(accept);
        if (!send_envelope(stream_id, MessageKind::ForwardAccept, accept_json.dump(), false)) {
            close_tcp_relay(relay, true);
        }
    }
}

std::shared_ptr<MuxForwardManager::Impl::ForwardEntry> MuxForwardManager::Impl::entry_for_stream(
    std::uint32_t stream_id
) const {
    const std::map<std::uint32_t, std::shared_ptr<TcpRelay>>::const_iterator tcp =
        tcp_relays_.find(stream_id);
    if (tcp != tcp_relays_.end() && tcp->second) {
        return tcp->second->entry;
    }
    const std::map<std::uint32_t, std::shared_ptr<UdpRelay>>::const_iterator udp =
        udp_relays_.find(stream_id);
    if (udp != udp_relays_.end() && udp->second) {
        return udp->second->entry;
    }
    return std::shared_ptr<ForwardEntry>();
}

std::shared_ptr<MuxForwardManager::Impl::TcpRelay> MuxForwardManager::Impl::find_tcp_relay(
    std::uint32_t stream_id
) const {
    std::map<std::uint32_t, std::shared_ptr<TcpRelay>>::const_iterator it =
        tcp_relays_.find(stream_id);
    return it == tcp_relays_.end() ? std::shared_ptr<TcpRelay>() : it->second;
}

std::shared_ptr<MuxForwardManager::Impl::UdpRelay> MuxForwardManager::Impl::find_udp_relay(
    std::uint32_t stream_id
) const {
    std::map<std::uint32_t, std::shared_ptr<UdpRelay>>::const_iterator it =
        udp_relays_.find(stream_id);
    return it == udp_relays_.end() ? std::shared_ptr<UdpRelay>() : it->second;
}

void MuxForwardManager::Impl::tcp_events(std::uint32_t stream_id, int bits) {
    const std::shared_ptr<TcpRelay> relay = find_tcp_relay(stream_id);
    if (!relay || relay->closed || !relay->socket_ready) {
        return;
    }
    if ((bits & IO_READ) != 0) {
        tcp_socket_readable(relay);
    }
    if (relay->closed) {
        return;
    }
    if ((bits & IO_WRITE) != 0) {
        tcp_pump_to_socket(relay);
    }
}

void MuxForwardManager::Impl::tcp_socket_readable(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed || !relay->socket || relay->socket_read_eof) {
        return;
    }
    char buffer[FORWARD_READ_CHUNK];
    for (int i = 0; i < FORWARD_READS_PER_EVENT; ++i) {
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
            const std::vector<std::uint8_t> data(
                reinterpret_cast<std::uint8_t*>(buffer),
                reinterpret_cast<std::uint8_t*>(buffer) + result.bytes
            );
            if (!send_bytes(relay->stream_id, data, false)) {
                close_tcp_relay(relay, false);
                return;
            }
            if (relay->closed) {
                return;
            }
            continue;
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
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }
}

void MuxForwardManager::Impl::tcp_mux_data(
    const std::shared_ptr<TcpRelay>& relay,
    const std::vector<std::uint8_t>& data
) {
    if (!relay || relay->closed || relay->mux_eof) {
        return;
    }
    if (!relay->socket_ready) {
        const unsigned long limit = relay->entry ? relay->entry->max_forward_queued_bytes : 0UL;
        if (limit == 0UL) {
            reset_stream(relay->stream_id);
            close_tcp_relay(relay, false);
            return;
        }
        const std::size_t queued = relay->to_socket.size() - relay->to_socket_offset;
        if (data.size() > static_cast<std::size_t>(limit)
            || queued > static_cast<std::size_t>(limit) - data.size()) {
            reset_stream(relay->stream_id);
            close_tcp_relay(relay, false);
            return;
        }
        relay->to_socket.insert(relay->to_socket.end(), data.begin(), data.end());
        return;
    }

    const unsigned long limit = relay->entry ? relay->entry->max_forward_queued_bytes : 0UL;
    if (limit == 0UL) {
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }
    const std::size_t queued = relay->to_socket.size() - relay->to_socket_offset;
    if (data.size() > static_cast<std::size_t>(limit)
        || queued > static_cast<std::size_t>(limit) - data.size()) {
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }
    relay->to_socket.insert(relay->to_socket.end(), data.begin(), data.end());
    tcp_update_interest(relay);
    tcp_pump_to_socket(relay);
}

void MuxForwardManager::Impl::tcp_pump_to_socket(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed || !relay->socket_ready || !relay->socket) {
        return;
    }
    while (relay->to_socket_offset < relay->to_socket.size()) {
        const WriteResult result = relay->socket->write(
            reinterpret_cast<const char*>(relay->to_socket.data() + relay->to_socket_offset),
            relay->to_socket.size() - relay->to_socket_offset
        );
        if (result.status == IoStatus::Ok) {
            if (result.bytes == 0U) {
                break;
            }
            relay->to_socket_offset += result.bytes;
            continue;
        }
        if (result.status == IoStatus::WouldBlock) {
            tcp_update_interest(relay);
            return;
        }
        reset_stream(relay->stream_id);
        close_tcp_relay(relay, false);
        return;
    }

    relay->to_socket.clear();
    relay->to_socket_offset = 0U;
    if (relay->mux_eof && !relay->send_shutdown) {
        shutdown_port_forward_send(relay->socket->native_fd());
        relay->send_shutdown = true;
    }
    tcp_update_interest(relay);
    tcp_finish(relay);
}

void MuxForwardManager::Impl::tcp_update_interest(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed || !relay->socket_ready || !relay->socket
        || options_.loop == nullptr) {
        return;
    }
    int interest = 0;
    if (!relay->socket_read_eof) {
        interest |= IO_READ;
    }
    if (relay->to_socket_offset < relay->to_socket.size()) {
        interest |= IO_WRITE;
    }
    options_.loop->set_interest(relay->socket->native_fd(), interest);
}

void MuxForwardManager::Impl::tcp_send_fin(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed) {
        return;
    }
    send_bytes(relay->stream_id, std::vector<std::uint8_t>(), true);
}

void MuxForwardManager::Impl::tcp_finish(const std::shared_ptr<TcpRelay>& relay) {
    if (!relay || relay->closed) {
        return;
    }
    if (relay->socket_read_eof && relay->mux_eof
        && relay->to_socket_offset >= relay->to_socket.size()) {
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
    const std::uint32_t stream_id = relay->stream_id;
    if (relay->socket) {
        if (options_.loop != nullptr) {
            options_.loop->remove(relay->socket->native_fd());
        }
        relay->socket->close();
    }
    tcp_relays_.erase(stream_id);
    if (relay->entry && relay->entry->active_streams > 0UL) {
        --relay->entry->active_streams;
    }
    if (reset_mux) {
        reset_stream(stream_id);
    }
    forget_stream(stream_id);
}

std::shared_ptr<MuxForwardManager::Impl::TcpRelay> MuxForwardManager::Impl::begin_tcp_connect(
    const std::shared_ptr<ForwardEntry>& entry,
    std::uint32_t stream_id
) {
    if (!entry || entry->removed || entry->role != ForwardRole::Connect) {
        reset_stream(stream_id);
        forget_stream(stream_id);
        return std::shared_ptr<TcpRelay>();
    }
    if (entry->active_streams >= entry->max_streams) {
        reset_stream(stream_id);
        forget_stream(stream_id);
        return std::shared_ptr<TcpRelay>();
    }

    std::shared_ptr<TcpRelay> relay(new TcpRelay());
    relay->entry = entry;
    relay->stream_id = stream_id;
    ++entry->active_streams;
    tcp_relays_[stream_id] = relay;

    std::shared_ptr<UniqueSocket> holder(new UniqueSocket());
    const std::string endpoint = entry->connect_endpoint;
    const unsigned long timeout = options_.limits != nullptr
                                      ? options_.limits->connect_timeout_ms
                                      : DEFAULT_PORT_FORWARD_CONNECT_TIMEOUT_MS;

    if (options_.pool == nullptr) {
        try {
            holder->reset(connect_port_forward_socket(endpoint, "tcp", timeout));
            set_socket_nonblocking(holder->get(), true);
        } catch (const std::exception&) {
            holder->reset();
        }
        finish_tcp_connect(relay, holder);
        return relay;
    }

    std::weak_ptr<Impl> weak = shared_from_this();
    const bool posted = options_.pool->post([weak, relay, holder, endpoint, timeout]() {
        try {
            holder->reset(connect_port_forward_socket(endpoint, "tcp", timeout));
            set_socket_nonblocking(holder->get(), true);
        } catch (const std::exception&) {
            holder->reset();
        }
        std::shared_ptr<Impl> self = weak.lock();
        if (!self) {
            return;
        }
        self->options_.loop->post([weak, relay, holder]() {
            std::shared_ptr<Impl> owner = weak.lock();
            if (owner) {
                owner->finish_tcp_connect(relay, holder);
            }
        });
    });
    if (!posted) {
        reset_stream(stream_id);
        close_tcp_relay(relay, false);
    }
    return relay;
}

void MuxForwardManager::Impl::finish_tcp_connect(
    const std::shared_ptr<TcpRelay>& relay,
    const std::shared_ptr<UniqueSocket>& socket
) {
    if (!relay || relay->closed) {
        return;
    }
    if (!socket || !socket->valid()) {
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
    relay->socket_ready = true;

    std::weak_ptr<Impl> weak = shared_from_this();
    const std::uint32_t stream_id = relay->stream_id;
    const SOCKET fd = relay->socket->native_fd();
    if (options_.loop == nullptr || !options_.loop->add(fd, IO_READ, [weak, stream_id](int bits) {
            std::shared_ptr<Impl> self = weak.lock();
            if (self) {
                self->tcp_events(stream_id, bits);
            }
        })) {
        reset_stream(stream_id);
        close_tcp_relay(relay, false);
        return;
    }

    if (!relay->to_socket.empty()) {
        options_.loop->set_interest(fd, IO_READ | IO_WRITE);
    }
    if (relay->mux_eof && relay->to_socket.empty()) {
        shutdown_port_forward_send(fd);
        relay->send_shutdown = true;
    }
    tcp_pump_to_socket(relay);
    tcp_update_interest(relay);
    tcp_finish(relay);
}

void MuxForwardManager::Impl::on_dial(std::uint32_t stream_id, const ForwardDial& dial) {
    if (closed_) {
        reset_stream(stream_id);
        return;
    }
    std::map<std::pair<std::string, bool>, std::shared_ptr<ForwardEntry>>::iterator it =
        forwards_.find(std::make_pair(dial.forward_id, true));
    if (it == forwards_.end() || it->second->removed) {
        reset_stream(stream_id);
        forget_stream(stream_id);
        return;
    }
    const std::shared_ptr<ForwardEntry> entry = it->second;
    if (entry->role != ForwardRole::Connect) {
        reset_stream(stream_id);
        forget_stream(stream_id);
        return;
    }
    if (entry->protocol == ForwardProtocol::Tcp) {
        begin_tcp_connect(entry, stream_id);
    } else {
        begin_udp_connect(entry, stream_id);
    }
}

void MuxForwardManager::Impl::on_stream_data(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& data
) {
    if (closed_) {
        return;
    }
    const std::shared_ptr<TcpRelay> tcp = find_tcp_relay(stream_id);
    if (tcp) {
        tcp_mux_data(tcp, data);
        return;
    }
    const std::shared_ptr<UdpRelay> udp = find_udp_relay(stream_id);
    if (udp) {
        udp_stream_data(udp, data);
        return;
    }
    reset_stream(stream_id);
    forget_stream(stream_id);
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
    forget_stream(stream_id);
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
    forget_stream(stream_id);
}

void MuxForwardManager::Impl::close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    for (const auto& pending : preparing_)
        pending.second->cancelled = true;

    std::vector<std::shared_ptr<ForwardEntry>> entries;
    entries.reserve(forwards_.size());
    for (std::map<std::pair<std::string, bool>, std::shared_ptr<ForwardEntry>>::const_iterator it =
             forwards_.begin();
         it != forwards_.end();
         ++it) {
        entries.push_back(it->second);
    }
    forwards_.clear();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::shared_ptr<ForwardEntry>& entry = entries[i];
        entry->removed = true;
        bool retained = false;
        if (registry && entry->role == ForwardRole::Listen
            && (entry->listener.valid() || entry->udp_socket.valid())) {
            MuxForwardRegistry::Retained value;
            value.protocol = entry->protocol == ForwardProtocol::Tcp ? "tcp" : "udp";
            value.connect_endpoint = entry->connect_endpoint;
            value.bound_endpoint = entry->bound_endpoint;
            value.broker_id = broker_id;
            if (entry->listener.valid()) {
                if (options_.loop != nullptr) {
                    options_.loop->remove(entry->listener.get());
                }
                value.socket = std::move(entry->listener);
            }
            if (entry->udp_socket.valid()) {
                if (options_.loop != nullptr) {
                    options_.loop->remove(entry->udp_socket.get());
                }
                value.udp_socket = std::move(entry->udp_socket);
                const std::uint32_t stream_id = entry->udp_stream_id;
                entry->udp_bound = false;
                entry->udp_stream_id = 0U;
                udp_relays_.erase(stream_id);
                reset_stream(stream_id);
                forget_stream(stream_id);
            }
            registry->retain(
                broker_id,
                entry->forward_id,
                entry->role == ForwardRole::Connect,
                std::move(value)
            );
            entry->reserved = false;
            retained = true;
        }
        if (!retained && entry->reserved && ownership) {
            ownership->release_forward(broker_id);
            entry->reserved = false;
        }
    }

    std::vector<std::shared_ptr<TcpRelay>> tcp;
    tcp.reserve(tcp_relays_.size());
    for (std::map<std::uint32_t, std::shared_ptr<TcpRelay>>::const_iterator it =
             tcp_relays_.begin();
         it != tcp_relays_.end();
         ++it) {
        tcp.push_back(it->second);
    }
    tcp_relays_.clear();
    for (std::size_t i = 0; i < tcp.size(); ++i) {
        const std::shared_ptr<TcpRelay>& relay = tcp[i];
        if (relay->closed) {
            continue;
        }
        relay->closed = true;
        if (relay->socket) {
            if (options_.loop != nullptr) {
                options_.loop->remove(relay->socket->native_fd());
            }
            relay->socket->close();
        }
    }

    std::vector<std::shared_ptr<UdpRelay>> udp;
    udp.reserve(udp_relays_.size());
    for (std::map<std::uint32_t, std::shared_ptr<UdpRelay>>::const_iterator it =
             udp_relays_.begin();
         it != udp_relays_.end();
         ++it) {
        udp.push_back(it->second);
    }
    udp_relays_.clear();
    for (std::size_t i = 0; i < udp.size(); ++i) {
        const std::shared_ptr<UdpRelay>& relay = udp[i];
        if (relay->closed) {
            continue;
        }
        relay->closed = true;
        for (std::map<std::string, std::shared_ptr<UdpPeer>>::const_iterator peer =
                 relay->peers.begin();
             peer != relay->peers.end();
             ++peer) {
            if (peer->second->socket.valid()) {
                if (options_.loop != nullptr) {
                    options_.loop->remove(peer->second->socket.get());
                }
                peer->second->socket.reset();
            }
        }
        relay->peers.clear();
    }
}

// UDP forwarding -----------------------------------------------------------

void MuxForwardManager::Impl::udp_events(std::uint32_t stream_id, int bits) {
    if ((bits & IO_READ) != 0) {
        udp_listen_ready(stream_id);
    }
}

void MuxForwardManager::Impl::udp_listen_ready(std::uint32_t stream_id) {
    const std::shared_ptr<UdpRelay> relay = find_udp_relay(stream_id);
    if (!relay || relay->closed || !relay->listen || !relay->entry
        || !relay->entry->udp_socket.valid()) {
        return;
    }
    char buffer[FORWARD_UDP_BUFFER];
    for (int i = 0; i < FORWARD_DATAGRAMS_PER_EVENT; ++i) {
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
            if (!would_block_error(last_socket_error())) {
                return;
            }
            return;
        }
        const std::string peer =
            printable_port_forward_endpoint(reinterpret_cast<sockaddr*>(&peer_address), peer_len);
        const std::vector<std::uint8_t> data(
            reinterpret_cast<std::uint8_t*>(buffer),
            reinterpret_cast<std::uint8_t*>(buffer) + received
        );
        if (!send_datagram(stream_id, peer, data)) {
            return;
        }
    }
}

void MuxForwardManager::Impl::udp_stream_data(
    const std::shared_ptr<UdpRelay>& relay,
    const std::vector<std::uint8_t>& data
) {
    if (!relay || relay->closed) {
        return;
    }
    const std::size_t limit =
        static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes + 64U);
    if (data.size() > limit || relay->input.size() > limit - data.size()) {
        reset_stream(relay->stream_id);
        close_udp_relay(relay, false);
        return;
    }
    relay->input.insert(relay->input.end(), data.begin(), data.end());

    for (;;) {
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        std::size_t consumed = 0U;
        const remote_exec::mux::EnvelopeStatus status =
            remote_exec::mux::decode_envelope_status(relay->input, &kind, &body, &consumed);
        if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
            return;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            reset_stream(relay->stream_id);
            close_udp_relay(relay, false);
            return;
        }
        relay->input.erase(
            relay->input.begin(),
            relay->input.begin() + static_cast<std::ptrdiff_t>(consumed)
        );

        if (kind == MessageKind::DatagramHeader) {
            Json parsed = Json::parse(bytes_string(body), nullptr, false);
            remote_exec::wire::DatagramHeader header;
            std::string error;
            if (!relay->pending_peer.empty() || parsed.is_discarded()
                || !remote_exec::wire::decode(parsed, &header, &error) || header.peer.empty()
                || header.length > FORWARD_UDP_BUFFER) {
                reset_stream(relay->stream_id);
                close_udp_relay(relay, false);
                return;
            }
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
            udp_handle_datagram(relay, peer, body);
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
    const std::vector<std::uint8_t>& data
) {
    if (!relay || relay->closed) {
        return;
    }
    if (relay->listen) {
        if (!relay->entry || !relay->entry->udp_socket.valid()) {
            return;
        }
        try {
            const SocketAddress address = parse_port_forward_peer(peer);
            const char* payload = data.empty() ? "" : reinterpret_cast<const char*>(data.data());
            (void)send_port_forward_datagram(
                relay->entry->udp_socket.get(),
                payload,
                data.size(),
                address.sockaddr_ptr(),
                address.address_len
            );
        } catch (const std::exception&) {
            return;
        }
        return;
    }

    if (!relay->destination_ready) {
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
        relay->pending_datagrams.push_back(std::make_pair(peer, data));
        relay->pending_bytes += queued_cost;
        return;
    }
    const std::shared_ptr<UdpPeer> socket = udp_peer_for(relay, peer);
    if (!socket || !socket->socket.valid()) {
        return;
    }
    const char* payload = data.empty() ? "" : reinterpret_cast<const char*>(data.data());
    (void)send_port_forward_datagram(
        socket->socket.get(),
        payload,
        data.size(),
        relay->destination.sockaddr_ptr(),
        relay->destination.address_len
    );
}

void MuxForwardManager::Impl::begin_udp_connect(
    const std::shared_ptr<ForwardEntry>& entry,
    std::uint32_t stream_id
) {
    if (!entry || entry->removed || entry->role != ForwardRole::Connect) {
        reset_stream(stream_id);
        forget_stream(stream_id);
        return;
    }
    std::shared_ptr<UdpRelay> relay(new UdpRelay());
    relay->entry = entry;
    relay->stream_id = stream_id;
    relay->listen = false;
    udp_relays_[stream_id] = relay;

    std::shared_ptr<SocketAddress> destination(new SocketAddress());
    const std::string endpoint = entry->connect_endpoint;

    if (options_.pool == nullptr) {
        bool resolved = false;
        try {
            *destination = parse_port_forward_peer(endpoint);
            resolved = true;
        } catch (const std::exception&) {
            resolved = false;
        }
        finish_udp_resolve(relay, destination, resolved);
        return;
    }

    std::weak_ptr<Impl> weak = shared_from_this();
    const bool posted = options_.pool->post([weak, relay, destination, endpoint]() {
        bool resolved = false;
        try {
            *destination = parse_port_forward_peer(endpoint);
            resolved = true;
        } catch (const std::exception&) {
            resolved = false;
        }
        std::shared_ptr<Impl> self = weak.lock();
        if (!self) {
            return;
        }
        self->options_.loop->post([weak, relay, destination, resolved]() {
            std::shared_ptr<Impl> owner = weak.lock();
            if (owner) {
                owner->finish_udp_resolve(relay, destination, resolved);
            }
        });
    });
    if (!posted) {
        reset_stream(stream_id);
        close_udp_relay(relay, false);
    }
}

void MuxForwardManager::Impl::finish_udp_resolve(
    const std::shared_ptr<UdpRelay>& relay,
    const std::shared_ptr<SocketAddress>& destination,
    bool resolved
) {
    if (!relay || relay->closed) {
        return;
    }
    if (!resolved || !destination) {
        reset_stream(relay->stream_id);
        close_udp_relay(relay, false);
        return;
    }
    relay->destination = *destination;
    relay->destination_ready = true;

    if (!relay->input.empty()) {
        const std::vector<std::uint8_t> buffered = relay->input;
        relay->input.clear();
        udp_stream_data(relay, buffered);
    }

    if (!relay->pending_datagrams.empty()) {
        std::deque<std::pair<std::string, std::vector<std::uint8_t>>> pending;
        pending.swap(relay->pending_datagrams);
        relay->pending_bytes = 0U;
        for (std::size_t i = 0; i < pending.size(); ++i) {
            if (relay->closed) {
                return;
            }
            udp_handle_datagram(relay, pending[i].first, pending[i].second);
        }
    }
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
        return found->second;
    }

    const unsigned long limit = relay->entry ? relay->entry->max_udp_peers : 0UL;
    if (limit == 0UL) {
        return std::shared_ptr<UdpPeer>();
    }
    if (relay->peers.size() >= static_cast<std::size_t>(limit)) {
        return std::shared_ptr<UdpPeer>();
    }

    const int family = relay->destination.family == 0 ? AF_INET : relay->destination.family;
    SOCKET raw = create_socket_cloexec(family, SOCK_DGRAM, IPPROTO_UDP);
    if (raw == INVALID_SOCKET) {
        return std::shared_ptr<UdpPeer>();
    }
    if (!socket_set_nonblocking(raw, true)) {
        close_socket(raw);
        return std::shared_ptr<UdpPeer>();
    }

    std::shared_ptr<UdpPeer> socket(new UdpPeer());
    socket->socket.reset(raw);
    relay->peers[peer] = socket;

    std::weak_ptr<Impl> weak = shared_from_this();
    const std::uint32_t stream_id = relay->stream_id;
    if (options_.loop == nullptr || !options_.loop->add(raw, IO_READ, [weak, stream_id, peer](int) {
            std::shared_ptr<Impl> self = weak.lock();
            if (self) {
                self->udp_peer_ready(stream_id, peer);
            }
        })) {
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
    if (!relay || relay->closed || relay->listen) {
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
            if (would_block_error(last_socket_error())) {
                return;
            }
            return;
        }
        const std::vector<std::uint8_t> data(
            reinterpret_cast<std::uint8_t*>(buffer),
            reinterpret_cast<std::uint8_t*>(buffer) + received
        );
        if (!send_datagram(stream_id, peer, data)) {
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
        it->second->closed = true;
    }
    relay->peers.clear();
    relay->input.clear();
    relay->pending_datagrams.clear();
    relay->pending_bytes = 0U;
    udp_relays_.erase(stream_id);
    if (relay->listen && relay->entry) {
        if (relay->entry->udp_socket.valid()) {
            if (options_.loop != nullptr) {
                options_.loop->remove(relay->entry->udp_socket.get());
            }
            relay->entry->udp_socket.reset();
        }
        relay->entry->udp_bound = false;
        relay->entry->udp_stream_id = 0U;
    }
    if (reset_mux) {
        reset_stream(stream_id);
    }
    forget_stream(stream_id);
}

MuxForwardManager::MuxForwardManager(const Options& options) : impl_(new Impl(options)) {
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
    impl_->register_forward_async(registration, done);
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
    const remote_exec::wire::ForwardDial& dial
) {
    impl_->on_dial(stream_id, dial);
}

void MuxForwardManager::on_stream_data(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& data
) {
    impl_->on_stream_data(stream_id, data);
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

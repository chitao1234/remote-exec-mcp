#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "core/config.h"
#include "core/event_loop.h"
#include "core/json_value.h"
#include "generated/wire_types.h"
#include "mux/mux_ownership.h"
#include "platform/socket.h"

class BlockingPool;
class EventLoop;

// Listener-side forwarding for one yamux connection. It owns bound listeners
// and UDP sockets, dials the connect side on demand, and relays TCP streams or
// UDP datagram envelopes over raw mux streams.

// Retains listener sockets briefly across connection loss so a reconnecting
// broker can re-register without rebinding or losing the public port.
class MuxForwardRegistry {
public:
    struct Retained {
        Retained() : protocol(), connect_endpoint(), bound_endpoint(), broker_id() {}

        std::string protocol;
        std::string connect_endpoint;
        std::string bound_endpoint;
        UniqueSocket socket;
        UniqueSocket udp_socket;
        std::string broker_id;
    };

    MuxForwardRegistry(
        const std::shared_ptr<MuxOwnership>& ownership,
        EventLoop* loop,
        std::uint64_t grace_ms
    );
    ~MuxForwardRegistry();

    void set_self(const std::weak_ptr<MuxForwardRegistry>& self);

    bool take(
        const std::string& broker_id,
        const std::string& forward_id,
        bool is_connect,
        const std::string& protocol,
        const std::string& connect_endpoint,
        Retained* out
    );
    void retain(
        const std::string& broker_id,
        const std::string& forward_id,
        bool is_connect,
        Retained&& value
    );
    void remove(const std::string& broker_id, const std::string& forward_id, bool is_connect);
    void shutdown();

private:
    typedef std::tuple<std::string, std::string, bool> Key;
    struct Entry {
        Entry() : retained(), detached_at_ms(0U) {}
        Retained retained;
        std::uint64_t detached_at_ms;
    };

    void schedule_sweep();
    void sweep_expired();
    void close_entry(Entry& entry);

    std::shared_ptr<MuxOwnership> ownership_;
    EventLoop* loop_;
    std::uint64_t grace_ms_;
    std::uint64_t sweep_interval_ms_;
    std::weak_ptr<MuxForwardRegistry> self_;
    BasicMutex mutex_;
    std::map<Key, Entry> entries_;
    std::uint64_t sweep_timer_;
    bool stopping_;
};

class MuxForwardManager {
public:
    struct Options {
        Options();

        const PortForwardLimitConfig* limits;
        EventLoop* loop;
        BlockingPool* pool;
        std::function<bool(std::uint32_t*)> open_stream;
        std::function<void(std::uint32_t, const std::vector<std::uint8_t>&, bool)> send;
        std::function<void(std::uint32_t)> reset;
        std::function<std::size_t(std::uint32_t)> queued_bytes;
        std::function<void(std::uint32_t)> mark_raw;
        std::function<void(std::uint32_t)> forget_raw;
        std::shared_ptr<MuxForwardRegistry> registry;
    };

    explicit MuxForwardManager(const Options& options);
    ~MuxForwardManager();

    using RegisterDone = std::function<void(const remote_exec::wire::ForwardRegisterAck&)>;
    // Registry ownership is installed before blocking preparation. Completion
    // returns to the connection loop; cancellation prevents a late bind commit.
    void register_forward_async(
        const remote_exec::wire::ForwardRegister& registration,
        const RegisterDone& done
    );
    void cancel_registration(const std::string& forward_id, remote_exec::wire::ForwardRole role);
    void remove_forward_async(const std::string& forward_id, const std::function<void()>& done);
    void remove_forward(const std::string& forward_id);
    void set_owner(const std::string& broker_id, const std::shared_ptr<MuxOwnership>& ownership);

    // Hands an inbound ForwardDial stream to the connect side.
    void on_dial(std::uint32_t stream_id, const remote_exec::wire::ForwardDial& dial);
    void on_stream_data(std::uint32_t stream_id, const std::vector<std::uint8_t>& data);
    void on_stream_closed(std::uint32_t stream_id);
    void on_stream_reset(std::uint32_t stream_id);
    void close();

    MuxForwardManager(const MuxForwardManager&) = delete;
    MuxForwardManager& operator=(const MuxForwardManager&) = delete;

private:
    struct Impl;

    std::shared_ptr<Impl> impl_;
};

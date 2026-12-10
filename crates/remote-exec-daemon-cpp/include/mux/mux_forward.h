#pragma once

#include <mutex>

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
#include "core/owned_bytes.h"
#include "core/stream.h"
#include "generated/wire_types.h"
#include "mux/mux_ownership.h"
#include "mux/receive_input.h"
#include "platform/socket.h"

class BlockingPool;
class EventLoop;

// Listener-side forwarding for one yamux connection. It owns bound listeners
// and UDP sockets, dials the connect side on demand, and relays TCP streams or
// UDP datagram envelopes over raw mux streams.

struct MuxForwardRole;

// One authority for each (broker, forward ID, role), including preparation,
// attachment, retirement and detached listener retention. Connection maps are
// indexes into these owners, never separate resource records.
class MuxForwardRegistry {
public:
    MuxForwardRegistry(
        const std::shared_ptr<MuxOwnership>& ownership,
        EventLoop* loop,
        std::uint64_t detached_retention_ms
    );
    ~MuxForwardRegistry();
    void set_self(const std::weak_ptr<MuxForwardRegistry>& self);
    std::shared_ptr<MuxForwardRole> acquire(
        const std::string& broker_id,
        const remote_exec::wire::ForwardRegister& registration,
        std::string* error,
        bool* quota_exhausted,
        const std::function<
            void(const std::shared_ptr<MuxForwardRole>&, const std::function<void()>&)>& remove = {}
    );
    void detached(const std::shared_ptr<MuxForwardRole>& role);
    void erase(const std::shared_ptr<MuxForwardRole>& role);
    void remove(
        const std::string& broker_id,
        const std::string& forward_id,
        const std::function<void()>& done
    );
    void evict_owner(const std::string& owner_token);
#ifdef REMOTE_EXEC_CPP_TESTING
    void expire_detached_for_testing(std::uint64_t now_ms);
#endif

    void shutdown();

private:
    typedef std::tuple<std::string, std::string, bool> Key;
    void request_sweep();
    void schedule_sweep();
    void sweep_expired(const EventLoop::TimerKey& fired);
    void expire_detached_locked(std::uint64_t now_ms);
    std::shared_ptr<MuxOwnership> ownership_;
    EventLoop* loop_;
    std::uint64_t detached_retention_ms_;
    std::weak_ptr<MuxForwardRegistry> self_;
    std::mutex mutex_;
    struct Entry {
        std::shared_ptr<MuxForwardRole> role;
        std::function<void(const std::function<void()>&)> remove;
        std::uint64_t detached_deadline = 0U;
        bool removing = false;
    };
    std::map<Key, Entry> entries_;
    EventLoop::Timer sweep_timer_;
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
        std::function<MuxSendResult(std::uint32_t, OwnedBytes&, bool)> send;
        std::function<void(std::uint32_t)> reset;
        remote_exec::mux::ReceiveInput::Consume consume;
        std::function<std::size_t(std::uint32_t)> queued_bytes;
        std::shared_ptr<MuxForwardRegistry> registry;
    };

    explicit MuxForwardManager(const Options& options);
    ~MuxForwardManager();

    using RegisterDone = std::function<void(const remote_exec::wire::ForwardRegisterAck&)>;
    // Registry ownership is installed before blocking preparation. Completion
    // returns to the connection loop; cancellation prevents a late bind commit.
    void register_forward_async(
        const remote_exec::wire::ForwardRegister& registration,
        const RegisterDone& done,
        std::uint32_t request_id = 0U
    );
    void cancel_registration(
        const std::string& forward_id,
        remote_exec::wire::ForwardRole role,
        std::uint32_t request_id
    );
    void remove_forward_async(const std::string& forward_id, const std::function<void()>& done);
    void remove_forward(const std::string& forward_id);
    void set_owner(
        const std::string& broker_id,
        const std::shared_ptr<MuxOwnership>& ownership,
        std::uint16_t protocol_minor
    );

    // Hands an inbound ForwardDial stream to the connect side.
    void on_dial(
        std::uint32_t stream_id,
        const remote_exec::wire::ForwardDial& dial,
        std::shared_ptr<remote_exec::mux::ReceiveInput> input = {}
    );
    void on_stream_data(std::uint32_t stream_id, OwnedBytes data);
    void on_stream_closed(std::uint32_t stream_id);
    void on_stream_reset(std::uint32_t stream_id);
    void on_stream_writable(std::uint32_t stream_id);
    bool owns_stream(std::uint32_t stream_id) const;
    void close();

    MuxForwardManager(const MuxForwardManager&) = delete;
    MuxForwardManager& operator=(const MuxForwardManager&) = delete;

private:
    struct Impl;

    std::shared_ptr<Impl> impl_;
};

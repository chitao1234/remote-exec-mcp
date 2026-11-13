#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/json_value.h"
#include "generated/wire_types.h"
#include "mux/mux_ownership.h"

class BlockingPool;
class EventLoop;

// Listener-side forwarding for one yamux connection. It owns bound listeners
// and UDP sockets, dials the connect side on demand, and relays TCP streams or
// UDP datagram envelopes over raw mux streams.
class MuxForwardManager {
public:
    struct Options {
        Options();

        const PortForwardLimitConfig* limits;
        std::shared_ptr<MuxOwnership> ownership;
        EventLoop* loop;
        BlockingPool* pool;
        std::function<bool(std::uint32_t*)> open_stream;
        std::function<void(std::uint32_t, const std::vector<std::uint8_t>&, bool)> send;
        std::function<void(std::uint32_t)> reset;
        std::function<std::size_t(std::uint32_t)> queued_bytes;
        std::function<void(std::uint32_t)> mark_raw;
        std::function<void(std::uint32_t)> forget_raw;
    };

    explicit MuxForwardManager(const Options& options);
    ~MuxForwardManager();

    // Binds a listen-side forward. On success, `listen_endpoint` receives the
    // locally selected endpoint. On failure, `error` receives a message.
    bool register_forward(
        const remote_exec::wire::ForwardRegister& registration,
        std::string* error,
        std::string* listen_endpoint,
        bool* quota_exhausted = nullptr,
        std::string* error_code = nullptr,
        Json* error_details = nullptr
    );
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

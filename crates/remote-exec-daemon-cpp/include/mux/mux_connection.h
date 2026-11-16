#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/stream.h"
#include "mux/mux_session.h"
#include "mux/yamux.h"
#include "platform/socket.h"

class EventLoop;
class MuxService;

// Loop-owned yamux connection. It owns the accepted stream, feeds the sans-I/O
// core, drains core output back to the socket, and drives a MuxSession.
class MuxConnection : public std::enable_shared_from_this<MuxConnection> {
public:
    MuxConnection(
        std::uint64_t id,
        std::size_t shard_index,
        const std::shared_ptr<Stream>& stream,
        EventLoop* loop,
        MuxService* service,
        const MuxSession::Options& session_options
    );
    ~MuxConnection();

    void start(const std::string& initial_input);
    void close();
    void request_close();
    bool closed() const;
    bool hello_complete() const;
    std::uint64_t id() const;
    std::size_t shard_index() const;

    // Session-facing output. Queues bytes and optionally FIN; flushes as much as
    // the peer window and socket allow.
    MuxSendResult send_stream(
        std::uint32_t stream_id,
        const std::vector<std::uint8_t>& bytes,
        bool finish
    );
    void reset_stream(std::uint32_t stream_id);

    // Allocates a locally initiated stream and flushes its SYN.
    bool open_stream(std::uint32_t* stream_id);
    // Bytes queued for the stream that have not reached the peer window yet.
    std::size_t queued_stream_bytes(std::uint32_t stream_id) const;

    MuxConnection(const MuxConnection&) = delete;
    MuxConnection& operator=(const MuxConnection&) = delete;

private:
    struct Outbound {
        Outbound() : data(), offset(0U), finish(false), fin_sent(false) {}

        std::vector<std::uint8_t> data;
        std::size_t offset;
        bool finish;
        bool fin_sent;
    };

    void on_events(int bits);
    void on_readable();
    void flush();
    bool drain_network();
    void append_core_output();
    void dispatch_events();
    void update_interest();
    void schedule_liveness(bool waiting_for_pong);
    void probe_liveness();
    void notify_writable(std::uint32_t stream_id);

    std::uint64_t id_;
    std::size_t shard_index_;
    SOCKET fd_;
    std::shared_ptr<Stream> stream_;
    EventLoop* loop_;
    MuxService* service_;
    remote_exec::mux::Connection core_;
    MuxSession::Options session_options_;
    std::shared_ptr<MuxSession> session_;
    std::vector<std::uint8_t> output_;
    std::size_t output_offset_;
    std::map<std::uint32_t, Outbound> pending_;
    bool started_;
    bool closed_;
    std::uint64_t hello_timer_;
    std::uint64_t liveness_timer_;
    std::uint32_t ping_sequence_;
    std::uint32_t pending_ping_;
    unsigned long missed_pongs_;
};

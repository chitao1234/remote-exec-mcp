#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/event_loop.h"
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
        EventLoop& loop,
        MuxService* service,
        const MuxSession::Options& session_options
    );
    ~MuxConnection();

    void start(const std::string& initial_input);
    void close(const std::string& failure = {});
    void request_close();
    bool closed() const;
    bool hello_complete() const;
    std::uint64_t id() const;
    std::size_t shard_index() const;

    // Session-facing output. Queues bytes and optionally FIN; flushes as much as
    // the peer window and socket allow.
    MuxSendResult send_stream(std::uint32_t stream_id, OwnedBytes& bytes, bool finish);
    void reset_stream(std::uint32_t stream_id);

    // Allocates a locally initiated stream and flushes its SYN.
    bool open_stream(std::uint32_t* stream_id);
    // Bytes queued for the stream that have not reached the peer window yet.
    std::size_t queued_stream_bytes(std::uint32_t stream_id) const;
#ifdef REMOTE_EXEC_CPP_TESTING
    static std::size_t budget_for_testing();
    static std::size_t data_budget_for_testing();
    std::size_t charged_for_testing() const { return retained_->bytes; }
    std::size_t buffered_for_testing() const {
        return retained_->bytes + core_.output_overhead_bytes()
               + output_.size() * remote_exec::mux::YAMUX_HEADER_LEN;
    }
    std::size_t retained_for_testing(std::uint32_t id) const {
        const auto found = pending_.find(id);
        std::size_t bytes = 0U;
        if (found != pending_.end())
            for (const auto& chunk : found->second.chunks)
                bytes += chunk.retained_size();
        return bytes;
    }
#endif

    MuxConnection(const MuxConnection&) = delete;
    MuxConnection& operator=(const MuxConnection&) = delete;

private:
    struct RetainedBytes {
        std::size_t bytes = 0U;
    };
    struct RetainedCharge {
        RetainedCharge(std::shared_ptr<RetainedBytes> owner, std::size_t bytes)
            : owner(std::move(owner)), bytes(bytes) {
            this->owner->bytes += bytes;
        }
        ~RetainedCharge() { owner->bytes -= bytes; }
        std::shared_ptr<RetainedBytes> owner;
        std::size_t bytes;
    };
    struct Outbound {
        std::deque<OwnedBytes> chunks;
        std::size_t bytes = 0U;
        bool finish = false;
    };
    struct NetworkChunk {
        explicit NetworkChunk(remote_exec::mux::OutputFrame value)
            : header(value.header), body(std::move(value.body)), size(header.size() + body.size()),
              data_stream(value.data_stream), data_fin(value.data_fin) {}
        std::array<std::uint8_t, remote_exec::mux::YAMUX_HEADER_LEN> header;
        OwnedBytes body;
        std::size_t size;
        std::uint32_t data_stream;
        bool data_fin;
        std::size_t header_offset = 0U;
        std::size_t attempt = 0U;
        int wait = 0;
    };
    void on_events(const SocketReadyEvents& events);
    void fail(const char* stage, const std::string& reason);
    void fail_transport(const char* stage);
    void close_core();
    void start_session();
    void request_pump(bool rescan = true);
    void wake_senders();
    void budget_released(std::size_t previous);
    void pump();
    bool read_once();
    bool write_once();
    bool encode_round();
    void discard_pending(std::uint32_t stream_id);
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
    EventLoop& loop_;
    MuxService* service_;
    remote_exec::mux::Connection core_;
    MuxSession::Options session_options_;
    std::shared_ptr<MuxSession> session_;
    std::shared_ptr<MuxConnectionLease> observed_;
    std::shared_ptr<MuxConnectionLease> lease_;
    std::deque<NetworkChunk> output_;
    std::size_t network_bytes_;
    std::shared_ptr<RetainedBytes> retained_;
    std::uint32_t next_outbound_;
    std::map<std::uint32_t, std::size_t> blocked_senders_;
    std::set<std::uint32_t> writable_notifications_;
    std::size_t scans_left_ = 0U;
    bool budget_released_ = false;
    bool pump_posted_;
    int ready_events_;
    std::vector<std::uint8_t> read_buffer_;
    std::map<std::uint32_t, Outbound> pending_;
    bool started_;
    bool closed_;
    EventLoop::Timer setup_timer_;
    EventLoop::Timer liveness_timer_;
    std::uint32_t ping_sequence_;
    std::uint32_t pending_ping_;
    unsigned long missed_pongs_;
};

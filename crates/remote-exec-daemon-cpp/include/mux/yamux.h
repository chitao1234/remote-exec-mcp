#pragma once

#include <array>
#include <cstddef>
#include <deque>

#include "core/owned_bytes.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace remote_exec {
namespace mux {

// Yamux wire header: version, type, 16-bit flags, stream id, length.
// The defined flag bits fit in the low byte, but the yamux wire field is a
// big-endian 16-bit value.
static constexpr std::size_t YAMUX_HEADER_LEN = 12U;
static constexpr std::uint8_t YAMUX_VERSION = 0U;
static constexpr std::uint32_t YAMUX_INITIAL_WINDOW = 256U * 1024U;
static constexpr std::uint32_t YAMUX_MAX_FRAME_DATA = 16U * 1024U;

enum class Mode : std::uint8_t { Client, Server };

enum class FrameType : std::uint8_t { Data = 0, WindowUpdate = 1, Ping = 2, GoAway = 3 };

enum class FrameFlag : std::uint8_t { Syn = 0x1U, Ack = 0x2U, Fin = 0x4U, Rst = 0x8U };

constexpr std::uint16_t operator|(FrameFlag left, FrameFlag right) {
    return static_cast<std::uint16_t>(left) | static_cast<std::uint16_t>(right);
}

constexpr bool has_frame_flag(std::uint16_t flags, FrameFlag flag) {
    return (flags & static_cast<std::uint16_t>(flag)) != 0U;
}

struct FrameHeader {
    std::uint8_t version;
    FrameType type;
    std::uint16_t flags;
    std::uint32_t stream_id;
    std::uint32_t length;

    FrameHeader();
};

enum class HeaderDecodeResult : std::uint8_t { Ok, Truncated, BadVersion, BadType, DataTooLarge };

std::array<std::uint8_t, YAMUX_HEADER_LEN> encode_frame_header(const FrameHeader& header);

// Decodes one header without exceptions. max_frame_data only constrains data
// frames; window update, ping, and go away lengths are opaque values.
HeaderDecodeResult decode_frame_header(
    const std::uint8_t* data,
    std::size_t len,
    FrameHeader* header,
    std::uint32_t max_frame_data = YAMUX_MAX_FRAME_DATA
);

enum class EventType : std::uint8_t {
    StreamOpened,
    StreamData,
    StreamClosed,
    StreamReset,
    StreamWritable,
    PingAck,
    ConnectionClosed,
    Error
};

struct Event {
    EventType type;
    std::uint32_t stream_id;
    OwnedBytes data;
    std::string message;
    std::uint32_t ping_value;

    Event();
};

struct OutputFrame {
    std::array<std::uint8_t, YAMUX_HEADER_LEN> header;
    OwnedBytes body;
    // Only stream data and its FIN advance an outgoing application stream.
    std::uint32_t data_stream = 0U;
    bool data_fin = false;
    std::size_t wire_size() const { return header.size() + body.size(); }
};

struct Config {
    std::uint32_t initial_window;
    std::uint32_t max_frame_data;
    std::uint32_t max_streams;
    std::size_t max_output_bytes;

    Config();
};

// Sans-I/O yamux connection state machine. Callers feed inbound bytes with
// on_input() and drain owned frames with take_output_frames(). No sockets, threads,
// or timers are involved.
class Connection {
public:
    explicit Connection(Mode mode, Config config = Config());

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    void on_input(OwnedBytes data);
#ifdef REMOTE_EXEC_CPP_TESTING
    void on_input(const std::uint8_t* data, std::size_t len) {
        on_input(OwnedBytes::copy(ByteView(data, len)));
    }
#endif

    std::vector<Event> take_events();
    std::deque<OutputFrame> take_output_frames();
#ifdef REMOTE_EXEC_CPP_TESTING
    // Fixture peers flatten their output; production keeps headers and payloads owned.
    std::vector<std::uint8_t> take_output();
#endif
    std::size_t output_bytes() const {
        return output_bytes_ + pending_updates_.size() * YAMUX_HEADER_LEN;
    }
#ifdef REMOTE_EXEC_CPP_TESTING
    std::size_t output_overhead_bytes() const {
        return (output_.size() + pending_updates_.size()) * YAMUX_HEADER_LEN;
    }
#endif
    void discard_output();
    bool write_open(std::uint32_t stream_id) const;

    // Allocates a locally initiated stream. The stream is usable immediately;
    // the peer acknowledges it with an ACK frame.
    bool open_stream(std::uint32_t* stream_id);

    // Queues as much of data as the peer send window allows. Returns true only
    // when the whole buffer was accepted.
    bool write_stream(std::uint32_t stream_id, OwnedBytes& data, std::size_t len);
#ifdef REMOTE_EXEC_CPP_TESTING
    bool write_stream(std::uint32_t stream_id, const std::uint8_t* data, std::size_t len);
#endif

    bool finish_stream(std::uint32_t stream_id);
    bool reset_stream(std::uint32_t stream_id);

    // Credits the application's consumption back to the peer once half of the
    // receive window has accumulated.
    bool consume_stream(std::uint32_t stream_id, std::size_t len);

    bool ping(std::uint32_t value);

    bool closed() const;
    bool failed() const;
    std::string last_error() const;

#ifdef REMOTE_EXEC_CPP_TESTING
    std::size_t stream_count() const;
#endif
    std::uint32_t send_window(std::uint32_t stream_id) const;
#ifdef REMOTE_EXEC_CPP_TESTING
    std::uint32_t recv_window(std::uint32_t stream_id) const;
#endif

private:
    struct StreamState {
        std::uint32_t id;
        std::uint32_t send_window;
        std::uint32_t recv_window;
        std::uint32_t pending_update;
        std::uint32_t unconsumed;
        bool acked;
        bool fin_sent;
        bool fin_received;
    };

    StreamState* find_stream(std::uint32_t stream_id);
    const StreamState* find_stream(std::uint32_t stream_id) const;

    bool accept_syn(const FrameHeader& header);
    void create_stream(std::uint32_t stream_id);
    bool valid_peer_stream_id(std::uint32_t stream_id) const;

    void process_input();
    bool handle_frame(const FrameHeader& header, OwnedBytes payload);
    bool handle_data(const FrameHeader& header, OwnedBytes payload);
    bool handle_window_update(const FrameHeader& header);
    bool handle_ping(const FrameHeader& header);
    bool handle_go_away(const FrameHeader& header);
    void close_from_peer(StreamState* stream);

    bool can_queue_frame(std::size_t payload_len) const;
    bool can_queue_bytes(std::size_t frame_bytes) const;
    bool queue_frame(
        FrameType type,
        std::uint16_t flags,
        std::uint32_t stream_id,
        std::uint32_t length,
        OwnedBytes payload = OwnedBytes()
    );
    bool send_ack(std::uint32_t stream_id);

    void emit(EventType type, std::uint32_t stream_id);
    void emit_data(std::uint32_t stream_id, OwnedBytes data);
    void emit_ping(EventType type, std::uint32_t value);
    void fail(const std::string& message);

    Mode mode_;
    Config config_;
    bool closed_;
    bool failed_;
    std::string last_error_;
    std::uint32_t next_stream_id_;
    std::map<std::uint32_t, StreamState> streams_;
    OwnedByteQueue input_;
    std::vector<Event> events_;
    std::deque<OutputFrame> output_;
    std::size_t output_bytes_ = 0U;
    std::map<std::uint32_t, std::uint32_t> pending_updates_;
};

} // namespace mux
} // namespace remote_exec

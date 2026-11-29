#include "mux/yamux.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace remote_exec {
namespace mux {

namespace {

const std::size_t YAMUX_DEFAULT_MAX_OUTPUT = 8U * 1024U * 1024U;

void write_u32_be(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>((value >> 24) & 0xffU);
    bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 16) & 0xffU);
    bytes[offset + 2U] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
    bytes[offset + 3U] = static_cast<std::uint8_t>(value & 0xffU);
}

std::uint16_t read_u16_be(const std::uint8_t* data) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(data[0]) << 8) | static_cast<std::uint16_t>(data[1])
    );
}

std::uint32_t read_u32_be(const std::uint8_t* data) {
    return (static_cast<std::uint32_t>(data[0]) << 24) | (static_cast<std::uint32_t>(data[1]) << 16)
           | (static_cast<std::uint32_t>(data[2]) << 8) | static_cast<std::uint32_t>(data[3]);
}

const char* header_decode_message(HeaderDecodeResult result) {
    switch (result) {
    case HeaderDecodeResult::Truncated:
        return "truncated frame header";
    case HeaderDecodeResult::BadVersion:
        return "invalid protocol version";
    case HeaderDecodeResult::BadType:
        return "invalid frame type";
    case HeaderDecodeResult::DataTooLarge:
        return "data frame exceeds maximum length";
    case HeaderDecodeResult::Ok:
        break;
    }
    return "";
}

} // namespace

FrameHeader::FrameHeader()
    : version(YAMUX_VERSION), type(FrameType::Data), flags(0U), stream_id(0U), length(0U) {
}

std::vector<std::uint8_t> encode_frame_header(const FrameHeader& header) {
    std::vector<std::uint8_t> bytes(YAMUX_HEADER_LEN, 0U);
    bytes[0] = header.version;
    bytes[1] = static_cast<std::uint8_t>(header.type);
    bytes[2] = static_cast<std::uint8_t>((header.flags >> 8) & 0xffU);
    bytes[3] = static_cast<std::uint8_t>(header.flags & 0xffU);
    write_u32_be(bytes, 4U, header.stream_id);
    write_u32_be(bytes, 8U, header.length);
    return bytes;
}

HeaderDecodeResult decode_frame_header(
    const std::uint8_t* data,
    std::size_t len,
    FrameHeader* header,
    std::uint32_t max_frame_data
) {
    if (data == nullptr || header == nullptr || len < YAMUX_HEADER_LEN) {
        return HeaderDecodeResult::Truncated;
    }
    if (data[0] != YAMUX_VERSION) {
        return HeaderDecodeResult::BadVersion;
    }
    if (data[1] > static_cast<std::uint8_t>(FrameType::GoAway)) {
        return HeaderDecodeResult::BadType;
    }

    const FrameType type = static_cast<FrameType>(data[1]);
    const std::uint32_t length = read_u32_be(data + 8U);
    if (type == FrameType::Data && length > max_frame_data) {
        return HeaderDecodeResult::DataTooLarge;
    }

    header->version = data[0];
    header->type = type;
    header->flags = read_u16_be(data + 2U);
    header->stream_id = read_u32_be(data + 4U);
    header->length = length;
    return HeaderDecodeResult::Ok;
}

Event::Event() : type(EventType::Error), stream_id(0U), ping_value(0U) {
}

Config::Config()
    : initial_window(YAMUX_INITIAL_WINDOW), max_frame_data(YAMUX_MAX_FRAME_DATA), max_streams(512U),
      max_output_bytes(YAMUX_DEFAULT_MAX_OUTPUT) {
}

Connection::Connection(Mode mode, Config config)
    : mode_(mode), config_(config), closed_(false), failed_(false),
      next_stream_id_(mode == Mode::Client ? 1U : 2U) {
    if (config_.max_frame_data == 0U || config_.max_frame_data > YAMUX_MAX_FRAME_DATA) {
        config_.max_frame_data = YAMUX_MAX_FRAME_DATA;
    }
    if (config_.max_output_bytes < YAMUX_HEADER_LEN + config_.max_frame_data) {
        config_.max_output_bytes = YAMUX_HEADER_LEN + config_.max_frame_data;
    }
}

void Connection::on_input(OwnedBytes data) {
    if (failed_ || data.empty())
        return;
    input_.append(std::move(data));
    process_input();
}

std::vector<Event> Connection::take_events() {
    std::vector<Event> events;
    events.swap(events_);
    return events;
}

void Connection::discard_output() {
    output_.clear();
    output_bytes_ = 0U;
    pending_updates_.clear();
}

std::deque<OutputFrame> Connection::take_output_frames() {
    for (const auto& pending : pending_updates_) {
        FrameHeader header;
        header.type = FrameType::WindowUpdate;
        header.stream_id = pending.first;
        header.length = pending.second;
        const auto encoded = encode_frame_header(header);
        OutputFrame frame;
        std::copy(encoded.begin(), encoded.end(), frame.header.begin());
        output_.push_back(std::move(frame));
    }
    pending_updates_.clear();
    std::deque<OutputFrame> output;
    output.swap(output_);
    output_bytes_ = 0U;
    return output;
}
#ifdef REMOTE_EXEC_CPP_TESTING
std::vector<std::uint8_t> Connection::take_output() {
    std::vector<std::uint8_t> output;
    for (auto& frame : take_output_frames()) {
        output.insert(output.end(), frame.header.begin(), frame.header.end());
        const auto body = frame.body.flatten();
        output.insert(output.end(), body.begin(), body.end());
    }
    return output;
}
#endif

bool Connection::open_stream(std::uint32_t* stream_id) {
    if (stream_id == nullptr || closed_ || failed_) {
        return false;
    }
    if (streams_.size() >= config_.max_streams) {
        return false;
    }
    if (next_stream_id_ == 0U || next_stream_id_ > std::numeric_limits<std::uint32_t>::max() - 2U) {
        return false;
    }

    const std::uint32_t id = next_stream_id_;
    next_stream_id_ += 2U;
    if (create_stream(id) == nullptr) {
        return false;
    }
    if (!queue_frame(
            FrameType::Data,
            static_cast<std::uint16_t>(FrameFlag::Syn),
            id,
            0U,
            OwnedBytes()
        )) {
        return false;
    }

    *stream_id = id;
    return true;
}

bool Connection::write_stream(std::uint32_t stream_id, OwnedBytes& data, std::size_t len) {
    if (failed_) {
        return false;
    }
    StreamState* stream = find_stream(stream_id);
    if (stream == nullptr || stream->fin_sent) {
        return false;
    }
    if (len == 0U) {
        return true;
    }
    if (len > data.size()) {
        return false;
    }
    if (len > stream->send_window) {
        return false;
    }
    const std::size_t required_frames =
        (len + static_cast<std::size_t>(config_.max_frame_data) - 1U)
        / static_cast<std::size_t>(config_.max_frame_data);
    const std::size_t required_output = len + required_frames * YAMUX_HEADER_LEN;
    if (!can_queue_bytes(required_output)) {
        return false;
    }

    std::size_t remaining = len;
    while (remaining > 0U) {
        const std::size_t chunk =
            std::min(remaining, static_cast<std::size_t>(config_.max_frame_data));
        if (!queue_frame(
                FrameType::Data,
                0U,
                stream_id,
                static_cast<std::uint32_t>(chunk),
                data.slice(0U, chunk)
            )) {
            return false;
        }
        stream->send_window -= static_cast<std::uint32_t>(chunk);
        data.consume(chunk);
        remaining -= chunk;
    }
    return true;
}

#ifdef REMOTE_EXEC_CPP_TESTING
bool Connection::write_stream(std::uint32_t stream_id, const std::uint8_t* bytes, std::size_t len) {
    if (!bytes && len)
        return false;
    auto owned = OwnedBytes::copy(ByteView(bytes, len));
    return write_stream(stream_id, owned, len);
}
#endif

bool Connection::finish_stream(std::uint32_t stream_id) {
    if (failed_) {
        return false;
    }
    StreamState* stream = find_stream(stream_id);
    if (stream == nullptr || stream->fin_sent) {
        return false;
    }
    if (!queue_frame(
            FrameType::Data,
            static_cast<std::uint16_t>(FrameFlag::Fin),
            stream_id,
            0U,
            OwnedBytes()
        )) {
        return false;
    }
    stream->fin_sent = true;
    if (stream->fin_received) {
        streams_.erase(stream_id);
    }
    return true;
}

bool Connection::reset_stream(std::uint32_t stream_id) {
    if (failed_) {
        return false;
    }
    if (find_stream(stream_id) == nullptr) {
        return false;
    }
    if (!queue_frame(
            FrameType::Data,
            static_cast<std::uint16_t>(FrameFlag::Rst),
            stream_id,
            0U,
            OwnedBytes()
        )) {
        return false;
    }
    streams_.erase(stream_id);
    return true;
}

bool Connection::consume_stream(std::uint32_t stream_id, std::size_t len) {
    if (failed_) {
        return false;
    }
    StreamState* stream = find_stream(stream_id);
    if (stream == nullptr) {
        return false;
    }
    if (len == 0U || stream->unconsumed == 0U) {
        return true;
    }

    const std::uint32_t consumed =
        static_cast<std::uint32_t>(std::min(len, static_cast<std::size_t>(stream->unconsumed)));
    stream->unconsumed -= consumed;
    stream->pending_update += consumed;

    if (stream->pending_update >= config_.initial_window / 2U) {
        const std::uint32_t delta = stream->pending_update;
        stream->pending_update = 0U;
        if (stream->recv_window > std::numeric_limits<std::uint32_t>::max() - delta) {
            fail("receive window overflow");
            return false;
        }
        stream->recv_window += delta;
        return queue_frame(FrameType::WindowUpdate, 0U, stream_id, delta, OwnedBytes());
    }
    return true;
}

bool Connection::ping(std::uint32_t value) {
    if (closed_ || failed_) {
        return false;
    }
    return queue_frame(
        FrameType::Ping,
        static_cast<std::uint16_t>(FrameFlag::Syn),
        0U,
        value,
        OwnedBytes()
    );
}

bool Connection::closed() const {
    return closed_;
}

bool Connection::failed() const {
    return failed_;
}

std::string Connection::last_error() const {
    return last_error_;
}

Mode Connection::mode() const {
    return mode_;
}

bool Connection::write_open(std::uint32_t id) const {
    const auto stream = find_stream(id);
    return stream && !stream->fin_sent && !closed_ && !failed_;
}

bool Connection::has_stream(std::uint32_t id) const {
    return find_stream(id) != nullptr;
}

std::size_t Connection::stream_count() const {
    return streams_.size();
}

std::uint32_t Connection::send_window(std::uint32_t stream_id) const {
    const StreamState* stream = find_stream(stream_id);
    return stream == nullptr ? 0U : stream->send_window;
}

std::uint32_t Connection::recv_window(std::uint32_t stream_id) const {
    const StreamState* stream = find_stream(stream_id);
    return stream == nullptr ? 0U : stream->recv_window;
}

Connection::StreamState* Connection::find_stream(std::uint32_t stream_id) {
    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    return it == streams_.end() ? nullptr : &it->second;
}

const Connection::StreamState* Connection::find_stream(std::uint32_t stream_id) const {
    std::map<std::uint32_t, StreamState>::const_iterator it = streams_.find(stream_id);
    return it == streams_.end() ? nullptr : &it->second;
}

bool Connection::accept_syn(const FrameHeader& header) {
    if (streams_.find(header.stream_id) != streams_.end()) {
        fail("duplicate stream");
        return false;
    }
    if (!valid_peer_stream_id(header.stream_id)) {
        fail("invalid inbound stream id");
        return false;
    }
    if (streams_.size() >= config_.max_streams) {
        // Capacity rejects this stream only. The caller will find no stream
        // state and discard its payload while continuing the connection.
        return queue_frame(
            FrameType::Data,
            static_cast<std::uint16_t>(FrameFlag::Rst),
            header.stream_id,
            0U,
            OwnedBytes()
        );
    }
    if (create_stream(header.stream_id) == nullptr) {
        fail("duplicate stream");
        return false;
    }

    emit(EventType::StreamOpened, header.stream_id);
    return send_ack(header.stream_id);
}

Connection::StreamState* Connection::create_stream(std::uint32_t stream_id) {
    StreamState state;
    state.id = stream_id;
    state.send_window = config_.initial_window;
    state.recv_window = config_.initial_window;
    state.pending_update = 0U;
    state.unconsumed = 0U;
    state.acked = false;
    state.fin_sent = false;
    state.fin_received = false;

    const std::pair<std::map<std::uint32_t, StreamState>::iterator, bool> inserted =
        streams_.insert(std::make_pair(stream_id, state));
    return inserted.second ? &inserted.first->second : nullptr;
}

bool Connection::valid_peer_stream_id(std::uint32_t stream_id) const {
    if (stream_id == 0U) {
        return false;
    }
    const bool odd = (stream_id & 1U) != 0U;
    return mode_ == Mode::Client ? !odd : odd;
}

void Connection::process_input() {
    while (!failed_ && input_.size() >= YAMUX_HEADER_LEN) {
        std::uint8_t bytes[YAMUX_HEADER_LEN];
        input_.copy_to(bytes, sizeof(bytes));
        FrameHeader header;
        const auto result =
            decode_frame_header(bytes, sizeof(bytes), &header, config_.max_frame_data);
        if (result != HeaderDecodeResult::Ok) {
            fail(header_decode_message(result));
            return;
        }
        const auto payload_len =
            header.type == FrameType::Data ? static_cast<std::size_t>(header.length) : 0U;
        const auto frame_len = YAMUX_HEADER_LEN + payload_len;
        if (input_.size() < frame_len) {
            input_.begin_assembly(frame_len);
            break;
        }
        auto frame = input_.take(frame_len);
        auto payload = frame.slice(YAMUX_HEADER_LEN, payload_len);
        if (!handle_frame(header, std::move(payload)))
            return;
    }
}

bool Connection::handle_frame(const FrameHeader& header, OwnedBytes payload) {
    switch (header.type) {
    case FrameType::Data:
        return handle_data(header, std::move(payload));
    case FrameType::WindowUpdate:
        return handle_window_update(header);
    case FrameType::Ping:
        return handle_ping(header);
    case FrameType::GoAway:
        return handle_go_away(header);
    }
    fail("invalid frame type");
    return false;
}

bool Connection::handle_data(const FrameHeader& header, OwnedBytes payload) {
    if (header.stream_id == 0U) {
        fail("data frame with zero stream id");
        return false;
    }
    if (has_frame_flag(header.flags, FrameFlag::Syn) && !accept_syn(header)) {
        return false;
    }

    StreamState* stream = find_stream(header.stream_id);
    if (stream == nullptr) {
        // A frame can race with a local reset or a fully closed stream.
        return true;
    }
    if (has_frame_flag(header.flags, FrameFlag::Rst)) {
        emit(EventType::StreamReset, header.stream_id);
        streams_.erase(header.stream_id);
        return true;
    }
    if (has_frame_flag(header.flags, FrameFlag::Ack)) {
        stream->acked = true;
    }

    if (header.length > 0U) {
        if (stream->fin_received) {
            fail("data received after stream FIN");
            return false;
        }
        if (header.length > stream->recv_window) {
            fail("receive window exceeded");
            return false;
        }
        stream->recv_window -= header.length;
        stream->unconsumed += header.length;
        emit_data(header.stream_id, std::move(payload));
    }

    if (has_frame_flag(header.flags, FrameFlag::Fin)) {
        close_from_peer(stream);
    }
    return true;
}

bool Connection::handle_window_update(const FrameHeader& header) {
    if (header.stream_id == 0U) {
        fail("window update with zero stream id");
        return false;
    }
    if (has_frame_flag(header.flags, FrameFlag::Syn) && !accept_syn(header)) {
        return false;
    }

    StreamState* stream = find_stream(header.stream_id);
    if (stream == nullptr) {
        return true;
    }
    if (has_frame_flag(header.flags, FrameFlag::Rst)) {
        emit(EventType::StreamReset, header.stream_id);
        streams_.erase(header.stream_id);
        return true;
    }
    if (has_frame_flag(header.flags, FrameFlag::Ack)) {
        stream->acked = true;
    }

    if (header.length > 0U) {
        if (stream->send_window > std::numeric_limits<std::uint32_t>::max() - header.length) {
            fail("send window overflow");
            return false;
        }
        const std::uint32_t previous = stream->send_window;
        stream->send_window += header.length;
        if (previous == 0U) {
            emit(EventType::StreamWritable, header.stream_id);
        }
    }

    if (has_frame_flag(header.flags, FrameFlag::Fin)) {
        close_from_peer(stream);
    }
    return true;
}

bool Connection::handle_ping(const FrameHeader& header) {
    if (has_frame_flag(header.flags, FrameFlag::Ack)) {
        emit_ping(EventType::PingAck, header.length);
        return true;
    }
    if (has_frame_flag(header.flags, FrameFlag::Syn)) {
        emit_ping(EventType::Ping, header.length);
        return queue_frame(
            FrameType::Ping,
            static_cast<std::uint16_t>(FrameFlag::Ack),
            0U,
            header.length,
            OwnedBytes()
        );
    }
    fail("ping frame without SYN or ACK");
    return false;
}

bool Connection::handle_go_away(const FrameHeader& header) {
    (void)header;
    closed_ = true;
    emit(EventType::ConnectionClosed, 0U);
    return true;
}

void Connection::close_from_peer(StreamState* stream) {
    if (!stream->fin_received) {
        stream->fin_received = true;
        emit(EventType::StreamClosed, stream->id);
    }
    if (stream->fin_sent) {
        streams_.erase(stream->id);
    }
}

bool Connection::can_queue_frame(std::size_t payload_len) const {
    return can_queue_bytes(YAMUX_HEADER_LEN + payload_len);
}

bool Connection::can_queue_bytes(std::size_t frame_bytes) const {
    return output_bytes() <= config_.max_output_bytes
           && frame_bytes <= config_.max_output_bytes - output_bytes();
}

bool Connection::queue_frame(
    FrameType type,
    std::uint16_t flags,
    std::uint32_t stream_id,
    std::uint32_t length,
    OwnedBytes payload
) {
    if (failed_) {
        return false;
    }
    if (type == FrameType::WindowUpdate && flags == 0U) {
        const auto found = pending_updates_.find(stream_id);
        if (found != pending_updates_.end()) {
            if (found->second > std::numeric_limits<std::uint32_t>::max() - length) {
                fail("pending window update overflow");
                return false;
            }
            found->second += length;
            return true;
        }
        if (!can_queue_frame(0U)) {
            fail("output buffer limit exceeded");
            return false;
        }
        pending_updates_[stream_id] = length;
        return true;
    }
    const std::size_t payload_len = type == FrameType::Data ? static_cast<std::size_t>(length) : 0U;
    if (!can_queue_frame(payload_len)) {
        fail("output buffer limit exceeded");
        return false;
    }

    FrameHeader header;
    header.version = YAMUX_VERSION;
    header.type = type;
    header.flags = flags;
    header.stream_id = stream_id;
    header.length = length;
    const std::vector<std::uint8_t> encoded = encode_frame_header(header);
    OutputFrame frame;
    std::copy(encoded.begin(), encoded.end(), frame.header.begin());
    frame.body = std::move(payload);
    if (type == FrameType::Data && (payload_len || has_frame_flag(flags, FrameFlag::Fin))) {
        frame.data_stream = stream_id;
        frame.data_fin = has_frame_flag(flags, FrameFlag::Fin);
    }
    output_bytes_ += YAMUX_HEADER_LEN + payload_len;
    output_.push_back(std::move(frame));
    return true;
}

bool Connection::send_ack(std::uint32_t stream_id) {
    return queue_frame(
        FrameType::WindowUpdate,
        static_cast<std::uint16_t>(FrameFlag::Ack),
        stream_id,
        0U,
        OwnedBytes()
    );
}

void Connection::emit(EventType type, std::uint32_t stream_id) {
    Event event;
    event.type = type;
    event.stream_id = stream_id;
    events_.push_back(std::move(event));
}

void Connection::emit_data(std::uint32_t stream_id, OwnedBytes data) {
    Event event;
    event.type = EventType::StreamData;
    event.stream_id = stream_id;
    event.data = std::move(data);
    events_.push_back(std::move(event));
}

void Connection::emit_ping(EventType type, std::uint32_t value) {
    Event event;
    event.type = type;
    event.ping_value = value;
    events_.push_back(std::move(event));
}

void Connection::fail(const std::string& message) {
    if (failed_) {
        return;
    }
    failed_ = true;
    closed_ = true;
    last_error_ = message;
    input_.clear();
    discard_output();

    Event event;
    event.type = EventType::Error;
    event.message = message;
    events_.push_back(std::move(event));
}

} // namespace mux
} // namespace remote_exec

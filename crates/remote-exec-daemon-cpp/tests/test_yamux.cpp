#include "mux/envelope.h"
#include "mux/yamux.h"

#include "test_assert.h"

#include <cstdint>
#include <string>
#include <vector>

namespace {

using namespace remote_exec::mux;

const std::uint16_t FLAG_SYN = static_cast<std::uint16_t>(FrameFlag::Syn);
const std::uint16_t FLAG_ACK = static_cast<std::uint16_t>(FrameFlag::Ack);
const std::uint16_t FLAG_FIN = static_cast<std::uint16_t>(FrameFlag::Fin);
const std::uint16_t FLAG_RST = static_cast<std::uint16_t>(FrameFlag::Rst);

std::vector<std::uint8_t> make_header(
    std::uint8_t version,
    std::uint8_t type,
    std::uint16_t flags,
    std::uint32_t stream_id,
    std::uint32_t length
) {
    FrameHeader header;
    header.version = version;
    header.type = static_cast<FrameType>(type);
    header.flags = flags;
    header.stream_id = stream_id;
    header.length = length;
    const auto bytes = encode_frame_header(header);
    return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

void feed(Connection& connection, const std::vector<std::uint8_t>& bytes) {
    connection.on_input(bytes.data(), bytes.size());
}

void pump(Connection& from, Connection& to) {
    const std::vector<std::uint8_t> output = from.take_output();
    if (!output.empty()) {
        to.on_input(output.data(), output.size());
    }
}

const Event* find_event(const std::vector<Event>& events, EventType type, std::uint32_t stream_id) {
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (events[i].type == type && events[i].stream_id == stream_id) {
            return &events[i];
        }
    }
    return nullptr;
}

std::vector<std::uint8_t> string_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

void append_varint(std::vector<std::uint8_t>* output, std::uint64_t value) {
    for (;;) {
        std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7fU);
        value >>= 7U;
        if (value != 0U) {
            byte |= 0x80U;
        }
        output->push_back(byte);
        if (value == 0U) {
            return;
        }
    }
}

void establish_stream(Connection& client, Connection& server, std::uint32_t* stream_id) {
    TEST_ASSERT(client.open_stream(stream_id));
    pump(client, server);
    const std::vector<Event> opened = server.take_events();
    TEST_ASSERT_EQ((opened.size()), (1U));
    TEST_ASSERT_EQ((opened[0].type), (EventType::StreamOpened));
    TEST_ASSERT_EQ((opened[0].stream_id), (*stream_id));

    const std::vector<std::uint8_t> ack = server.take_output();
    TEST_ASSERT_EQ((ack.size()), (YAMUX_HEADER_LEN));
    FrameHeader ack_header;
    TEST_ASSERT_EQ(
        (decode_frame_header(ack.data(), ack.size(), &ack_header)),
        (HeaderDecodeResult::Ok)
    );
    TEST_ASSERT_EQ((ack_header.type), (FrameType::WindowUpdate));
    TEST_ASSERT(has_frame_flag(ack_header.flags, FrameFlag::Ack));
    TEST_ASSERT_EQ((ack_header.stream_id), (*stream_id));
    client.on_input(ack.data(), ack.size());
    TEST_ASSERT(client.take_events().empty());
}

void test_header_round_trip() {
    FrameHeader data;
    data.version = YAMUX_VERSION;
    data.type = FrameType::Data;
    data.flags = FLAG_SYN | FLAG_ACK | FLAG_FIN | FLAG_RST;
    data.stream_id = 0x01020304U;
    data.length = 0x00001234U;

    const auto encoded = encode_frame_header(data);
    TEST_ASSERT_EQ((encoded.size()), (YAMUX_HEADER_LEN));
    const std::uint8_t expected[] =
        {0x00U, 0x00U, 0x00U, 0x0fU, 0x01U, 0x02U, 0x03U, 0x04U, 0x00U, 0x00U, 0x12U, 0x34U};
    for (std::size_t i = 0; i < YAMUX_HEADER_LEN; ++i) {
        TEST_ASSERT_EQ((encoded[i]), (expected[i]));
    }

    FrameHeader decoded;
    TEST_ASSERT_EQ(
        (decode_frame_header(encoded.data(), encoded.size(), &decoded)),
        (HeaderDecodeResult::Ok)
    );
    TEST_ASSERT_EQ((decoded.version), (YAMUX_VERSION));
    TEST_ASSERT_EQ((decoded.type), (FrameType::Data));
    TEST_ASSERT_EQ((decoded.flags), (data.flags));
    TEST_ASSERT_EQ((decoded.stream_id), (data.stream_id));
    TEST_ASSERT_EQ((decoded.length), (data.length));

    FrameHeader update;
    update.type = FrameType::WindowUpdate;
    update.flags = FLAG_ACK;
    update.stream_id = 0x89abcdefU;
    update.length = 0x05060708U;
    const auto update_bytes = encode_frame_header(update);
    const std::uint8_t expected_update[] =
        {0x00U, 0x01U, 0x00U, 0x02U, 0x89U, 0xabU, 0xcdU, 0xefU, 0x05U, 0x06U, 0x07U, 0x08U};
    for (std::size_t i = 0; i < YAMUX_HEADER_LEN; ++i) {
        TEST_ASSERT_EQ((update_bytes[i]), (expected_update[i]));
    }
    TEST_ASSERT_EQ(
        (decode_frame_header(update_bytes.data(), update_bytes.size(), &decoded)),
        (HeaderDecodeResult::Ok)
    );
    TEST_ASSERT_EQ((decoded.type), (FrameType::WindowUpdate));
    TEST_ASSERT_EQ((decoded.stream_id), (update.stream_id));
    TEST_ASSERT_EQ((decoded.length), (update.length));
}

void test_owned_bytes_copy_from_an_offset_view() {
    const std::uint8_t source[] = {0x10U, 0x21U, 0x32U, 0x43U, 0x54U, 0x65U};
    auto copied = OwnedBytes::copy(ByteView(source + 1U, 4U));
    TEST_ASSERT_EQ((copied.flatten()), (std::vector<std::uint8_t>{0x21U, 0x32U, 0x43U, 0x54U}));
}

void test_header_rejects() {
    FrameHeader decoded;
    const std::vector<std::uint8_t> header = make_header(0U, 0U, 0U, 1U, 0U);

    TEST_ASSERT_EQ(
        (decode_frame_header(header.data(), header.size() - 1U, &decoded)),
        (HeaderDecodeResult::Truncated)
    );
    TEST_ASSERT_EQ((decode_frame_header(nullptr, 0U, &decoded)), (HeaderDecodeResult::Truncated));
    TEST_ASSERT_EQ(
        (decode_frame_header(header.data(), header.size(), nullptr)),
        (HeaderDecodeResult::Truncated)
    );

    const std::vector<std::uint8_t> bad_version = make_header(1U, 0U, 0U, 1U, 0U);
    TEST_ASSERT_EQ(
        (decode_frame_header(bad_version.data(), bad_version.size(), &decoded)),
        (HeaderDecodeResult::BadVersion)
    );

    const std::vector<std::uint8_t> bad_type = make_header(0U, 4U, 0U, 1U, 0U);
    TEST_ASSERT_EQ(
        (decode_frame_header(bad_type.data(), bad_type.size(), &decoded)),
        (HeaderDecodeResult::BadType)
    );

    const std::vector<std::uint8_t> oversized =
        make_header(0U, 0U, 0U, 1U, YAMUX_MAX_FRAME_DATA + 1U);
    TEST_ASSERT_EQ(
        (decode_frame_header(oversized.data(), oversized.size(), &decoded)),
        (HeaderDecodeResult::DataTooLarge)
    );

    const std::vector<std::uint8_t> max_data = make_header(0U, 0U, 0U, 1U, YAMUX_MAX_FRAME_DATA);
    TEST_ASSERT_EQ(
        (decode_frame_header(max_data.data(), max_data.size(), &decoded)),
        (HeaderDecodeResult::Ok)
    );

    const std::vector<std::uint8_t> large_update =
        make_header(0U, 1U, 0U, 1U, YAMUX_MAX_FRAME_DATA + 1U);
    TEST_ASSERT_EQ(
        (decode_frame_header(large_update.data(), large_update.size(), &decoded)),
        (HeaderDecodeResult::Ok)
    );
    TEST_ASSERT_EQ((decoded.length), (YAMUX_MAX_FRAME_DATA + 1U));
}

void test_handshake_and_bidirectional_data() {
    Connection client(Mode::Client);
    Connection server(Mode::Server);

    std::uint32_t stream_id = 0U;
    establish_stream(client, server, &stream_id);
    TEST_ASSERT_NE(((stream_id & 1U)), (0U));

    const std::string request = "hello yamux";
    TEST_ASSERT(client.write_stream(
        stream_id,
        reinterpret_cast<const std::uint8_t*>(request.data()),
        request.size()
    ));
    pump(client, server);
    std::vector<Event> events = server.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamData));
    TEST_ASSERT_EQ((events[0].stream_id), (stream_id));
    TEST_ASSERT_EQ((events[0].data.flatten()), (string_bytes(request)));
    TEST_ASSERT_EQ((server.recv_window(stream_id)), (YAMUX_INITIAL_WINDOW - request.size()));
    TEST_ASSERT(server.consume_stream(stream_id, request.size()));

    const std::string response = "world";
    TEST_ASSERT(server.write_stream(
        stream_id,
        reinterpret_cast<const std::uint8_t*>(response.data()),
        response.size()
    ));
    pump(server, client);
    events = client.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamData));
    TEST_ASSERT_EQ((events[0].data.flatten()), (string_bytes(response)));
    TEST_ASSERT(client.consume_stream(stream_id, response.size()));

    const std::vector<std::uint8_t> bulk(YAMUX_INITIAL_WINDOW / 2U, 'x');
    TEST_ASSERT(client.write_stream(stream_id, bulk.data(), bulk.size()));
    pump(client, server);
    events = server.take_events();
    std::size_t received = 0U;
    for (std::size_t i = 0; i < events.size(); ++i) {
        TEST_ASSERT_EQ((events[i].type), (EventType::StreamData));
        TEST_ASSERT_EQ((events[i].stream_id), (stream_id));
        received += events[i].data.size();
    }
    TEST_ASSERT_EQ((received), (bulk.size()));
    TEST_ASSERT_EQ(
        (server.recv_window(stream_id)),
        (YAMUX_INITIAL_WINDOW - request.size() - bulk.size())
    );
    TEST_ASSERT(server.consume_stream(stream_id, received));

    const std::vector<std::uint8_t> window_update = server.take_output();
    TEST_ASSERT_EQ((window_update.size()), (YAMUX_HEADER_LEN));
    FrameHeader update_header;
    TEST_ASSERT_EQ(
        (decode_frame_header(window_update.data(), window_update.size(), &update_header)),
        (HeaderDecodeResult::Ok)
    );
    TEST_ASSERT_EQ((update_header.type), (FrameType::WindowUpdate));
    TEST_ASSERT_EQ((update_header.stream_id), (stream_id));
    TEST_ASSERT_EQ((update_header.length), (request.size() + bulk.size()));
    client.on_input(window_update.data(), window_update.size());

    events = client.take_events();
    TEST_ASSERT_EQ((find_event(events, EventType::StreamWritable, stream_id)), (nullptr));
    TEST_ASSERT_EQ((client.send_window(stream_id)), (YAMUX_INITIAL_WINDOW));

    TEST_ASSERT(client.finish_stream(stream_id));
    pump(client, server);
    events = server.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamClosed));
    TEST_ASSERT_EQ((events[0].stream_id), (stream_id));

    TEST_ASSERT(server.finish_stream(stream_id));
    pump(server, client);
    events = client.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamClosed));
    TEST_ASSERT_EQ((events[0].stream_id), (stream_id));

    TEST_ASSERT_EQ((client.stream_count()), (0U));
    TEST_ASSERT_EQ((server.stream_count()), (0U));
}

void test_send_window_exhaustion() {
    Connection client(Mode::Client);
    Connection server(Mode::Server);

    std::uint32_t stream_id = 0U;
    establish_stream(client, server, &stream_id);
    TEST_ASSERT_EQ((client.send_window(stream_id)), (YAMUX_INITIAL_WINDOW));

    const std::vector<std::uint8_t> chunk(YAMUX_MAX_FRAME_DATA, 'a');
    const std::uint32_t frames = YAMUX_INITIAL_WINDOW / YAMUX_MAX_FRAME_DATA;
    for (std::uint32_t i = 0U; i < frames; ++i) {
        TEST_ASSERT(client.write_stream(stream_id, chunk.data(), chunk.size()));
    }
    TEST_ASSERT_EQ((client.send_window(stream_id)), (0U));
    TEST_ASSERT(!client.write_stream(stream_id, chunk.data(), chunk.size()));
    TEST_ASSERT_EQ((client.send_window(stream_id)), (0U));

    pump(client, server);
    std::vector<Event> events = server.take_events();
    std::size_t received = 0U;
    for (std::size_t i = 0; i < events.size(); ++i) {
        TEST_ASSERT_EQ((events[i].type), (EventType::StreamData));
        received += events[i].data.size();
    }
    TEST_ASSERT_EQ((received), (YAMUX_INITIAL_WINDOW));
    TEST_ASSERT_EQ((server.recv_window(stream_id)), (0U));
    TEST_ASSERT(server.consume_stream(stream_id, received));
    TEST_ASSERT_EQ((server.recv_window(stream_id)), (YAMUX_INITIAL_WINDOW));

    pump(server, client);
    events = client.take_events();
    TEST_ASSERT_NE((find_event(events, EventType::StreamWritable, stream_id)), (nullptr));
    TEST_ASSERT_EQ((client.send_window(stream_id)), (YAMUX_INITIAL_WINDOW));
    TEST_ASSERT(client.write_stream(stream_id, chunk.data(), chunk.size()));
}

void test_reset() {
    Connection client(Mode::Client);
    Connection server(Mode::Server);

    std::uint32_t stream_id = 0U;
    establish_stream(client, server, &stream_id);

    TEST_ASSERT(client.reset_stream(stream_id));
    TEST_ASSERT_EQ((client.stream_count()), (0U));
    pump(client, server);
    std::vector<Event> events = server.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamReset));
    TEST_ASSERT_EQ((events[0].stream_id), (stream_id));
    TEST_ASSERT(!client.write_stream(stream_id, nullptr, 0U));
    TEST_ASSERT(!client.reset_stream(stream_id));

    std::uint32_t server_stream_id = 0U;
    TEST_ASSERT(server.open_stream(&server_stream_id));
    pump(server, client);
    events = client.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamOpened));
    pump(client, server);
    TEST_ASSERT(server.take_events().empty());

    TEST_ASSERT(server.reset_stream(server_stream_id));
    pump(server, client);
    events = client.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamReset));
    TEST_ASSERT_EQ((events[0].stream_id), (server_stream_id));
}

void test_ping_pong() {
    Connection client(Mode::Client);
    Connection server(Mode::Server);

    TEST_ASSERT(client.ping(0x01020304U));
    pump(client, server);
    std::vector<Event> events = server.take_events();
    TEST_ASSERT(events.empty());

    pump(server, client);
    events = client.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::PingAck));
    TEST_ASSERT_EQ((events[0].ping_value), (0x01020304U));

    TEST_ASSERT(server.ping(0xffffffffU));
    pump(server, client);
    events = client.take_events();
    TEST_ASSERT(events.empty());

    pump(client, server);
    events = server.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::PingAck));
    TEST_ASSERT_EQ((events[0].ping_value), (0xffffffffU));
}

void test_stream_id_parity() {
    Connection client(Mode::Client);
    Connection server(Mode::Server);

    std::uint32_t first_client = 0U;
    std::uint32_t second_client = 0U;
    TEST_ASSERT(client.open_stream(&first_client));
    TEST_ASSERT(client.open_stream(&second_client));
    TEST_ASSERT_EQ((first_client), (1U));
    TEST_ASSERT_EQ((second_client), (3U));

    std::uint32_t first_server = 0U;
    std::uint32_t second_server = 0U;
    TEST_ASSERT(server.open_stream(&first_server));
    TEST_ASSERT(server.open_stream(&second_server));
    TEST_ASSERT_EQ((first_server), (2U));
    TEST_ASSERT_EQ((second_server), (4U));

    pump(server, client);
    std::vector<Event> events = client.take_events();
    TEST_ASSERT_NE((find_event(events, EventType::StreamOpened, first_server)), (nullptr));
    TEST_ASSERT_NE((find_event(events, EventType::StreamOpened, second_server)), (nullptr));

    pump(client, server);
    events = server.take_events();
    TEST_ASSERT_NE((find_event(events, EventType::StreamOpened, first_client)), (nullptr));
    TEST_ASSERT_NE((find_event(events, EventType::StreamOpened, second_client)), (nullptr));

    Connection server_only(Mode::Server);
    feed(server_only, make_header(0U, 0U, FLAG_SYN, 2U, 0U));
    events = server_only.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::Error));
    TEST_ASSERT(server_only.closed());
    TEST_ASSERT(!server_only.last_error().empty());

    Connection client_only(Mode::Client);
    feed(client_only, make_header(0U, 0U, FLAG_SYN, 1U, 0U));
    events = client_only.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::Error));
}

void test_max_streams() {
    Config config;
    config.max_streams = 2U;
    Connection client(Mode::Client, config);

    std::uint32_t stream_id = 0U;
    TEST_ASSERT(client.open_stream(&stream_id));
    TEST_ASSERT(client.open_stream(&stream_id));
    TEST_ASSERT(!client.open_stream(&stream_id));
    TEST_ASSERT_EQ((client.stream_count()), (2U));

    Connection server(Mode::Server, config);
    feed(server, make_header(0U, 0U, FLAG_SYN, 1U, 0U));
    TEST_ASSERT_EQ((server.stream_count()), (1U));
    std::vector<Event> events = server.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamOpened));

    feed(server, make_header(0U, 0U, FLAG_SYN, 3U, 0U));
    TEST_ASSERT_EQ((server.stream_count()), (2U));
    events = server.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamOpened));

    server.take_output();
    auto excess = make_header(0U, 0U, FLAG_SYN, 5U, 3U);
    const auto payload = string_bytes("new");
    excess.insert(excess.end(), payload.begin(), payload.end());
    const auto excess_update = make_header(0U, 1U, FLAG_SYN, 7U, 256U);
    excess.insert(excess.end(), excess_update.begin(), excess_update.end());
    feed(server, excess);
    events = server.take_events();
    TEST_ASSERT(events.empty());
    TEST_ASSERT(!server.failed());
    TEST_ASSERT(!server.closed());
    TEST_ASSERT_EQ((server.stream_count()), (2U));
    const auto rejected = server.take_output();
    TEST_ASSERT_EQ((rejected.size()), (2U * YAMUX_HEADER_LEN));
    for (std::size_t index = 0U; index < 2U; ++index) {
        FrameHeader header;
        TEST_ASSERT_EQ(
            (decode_frame_header(
                rejected.data() + index * YAMUX_HEADER_LEN,
                YAMUX_HEADER_LEN,
                &header
            )),
            (HeaderDecodeResult::Ok)
        );
        TEST_ASSERT(has_frame_flag(header.flags, FrameFlag::Rst));
        TEST_ASSERT_EQ((header.stream_id), ((index == 0U ? 5U : 7U)));
    }

    auto established_data = make_header(0U, 0U, 0U, 1U, 3U);
    established_data.insert(established_data.end(), payload.begin(), payload.end());
    const auto ping = make_header(0U, 2U, FLAG_SYN, 0U, 42U);
    established_data.insert(established_data.end(), ping.begin(), ping.end());
    feed(server, established_data);
    events = server.take_events();
    TEST_ASSERT_NE((find_event(events, EventType::StreamData, 1U)), (nullptr));
    TEST_ASSERT_EQ((find_event(events, EventType::StreamData, 1U)->data.flatten()), (payload));
    const auto pong = server.take_output();
    FrameHeader pong_header;
    TEST_ASSERT_EQ(
        (decode_frame_header(pong.data(), pong.size(), &pong_header)),
        (HeaderDecodeResult::Ok)
    );
    TEST_ASSERT_EQ((pong_header.type), (FrameType::Ping));
    TEST_ASSERT(has_frame_flag(pong_header.flags, FrameFlag::Ack));
    TEST_ASSERT_EQ((pong_header.length), (42U));

    feed(server, make_header(0U, 0U, FLAG_RST, 1U, 0U));
    server.take_events();
    feed(server, make_header(0U, 0U, FLAG_SYN, 9U, 0U));
    events = server.take_events();
    TEST_ASSERT_NE((find_event(events, EventType::StreamOpened, 9U)), (nullptr));
    TEST_ASSERT(!server.failed());
}

void test_protocol_errors() {
    Connection truncated(Mode::Server);
    const std::vector<std::uint8_t> header = make_header(0U, 0U, 0U, 1U, 0U);
    truncated.on_input(header.data(), 5U);
    TEST_ASSERT(truncated.take_events().empty());
    TEST_ASSERT(!truncated.failed());

    Connection bad_version(Mode::Server);
    feed(bad_version, make_header(1U, 0U, 0U, 1U, 0U));
    std::vector<Event> events = bad_version.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::Error));
    TEST_ASSERT(bad_version.failed());
    TEST_ASSERT(bad_version.closed());
    TEST_ASSERT_EQ((bad_version.last_error()), ("invalid protocol version"));

    Connection bad_type(Mode::Server);
    feed(bad_type, make_header(0U, 4U, 0U, 1U, 0U));
    events = bad_type.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::Error));
    TEST_ASSERT_EQ((bad_type.last_error()), ("invalid frame type"));

    Connection oversized(Mode::Server);
    feed(oversized, make_header(0U, 0U, FLAG_SYN, 1U, YAMUX_MAX_FRAME_DATA + 1U));
    events = oversized.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::Error));
    TEST_ASSERT_EQ((oversized.last_error()), ("data frame exceeds maximum length"));

    Config small;
    small.initial_window = 1024U;
    Connection window(Mode::Server, small);
    std::vector<std::uint8_t> syn = make_header(0U, 0U, FLAG_SYN, 1U, 1024U);
    syn.resize(YAMUX_HEADER_LEN + 1024U, 0U);
    feed(window, syn);
    events = window.take_events();
    TEST_ASSERT_EQ((events.size()), (2U));
    TEST_ASSERT_EQ((events[0].type), (EventType::StreamOpened));
    TEST_ASSERT_EQ((events[1].type), (EventType::StreamData));
    TEST_ASSERT_EQ((window.recv_window(1U)), (0U));

    std::vector<std::uint8_t> extra = make_header(0U, 0U, 0U, 1U, 1U);
    extra.push_back(0x2aU);
    feed(window, extra);
    events = window.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::Error));
    TEST_ASSERT_EQ((window.last_error()), ("receive window exceeded"));

    Connection duplicate(Mode::Server);
    const std::vector<std::uint8_t> syn_frame = make_header(0U, 0U, FLAG_SYN, 1U, 0U);
    feed(duplicate, syn_frame);
    TEST_ASSERT_EQ((duplicate.take_events().size()), (1U));
    feed(duplicate, syn_frame);
    events = duplicate.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::Error));
    TEST_ASSERT_EQ((duplicate.last_error()), ("duplicate stream"));
}

void test_data_after_fin_is_rejected_and_other_half_remains_writable() {
    Connection client(Mode::Client);
    Connection server(Mode::Server);
    std::uint32_t id;
    establish_stream(client, server, &id);
    TEST_ASSERT(client.finish_stream(id));
    pump(client, server);
    server.take_events();
    TEST_ASSERT(!client.write_open(id));
    TEST_ASSERT(server.write_open(id));
    auto illegal = make_header(0U, 0U, 0U, id, 1U);
    illegal.push_back('x');
    feed(server, illegal);
    TEST_ASSERT(server.failed());
    TEST_ASSERT_EQ((server.last_error()), ("data received after stream FIN"));
}

void test_go_away() {
    Connection server(Mode::Server);
    feed(server, make_header(0U, 3U, 0U, 0U, 0U));
    const std::vector<Event> events = server.take_events();
    TEST_ASSERT_EQ((events.size()), (1U));
    TEST_ASSERT_EQ((events[0].type), (EventType::ConnectionClosed));
    TEST_ASSERT(server.closed());
    TEST_ASSERT(!server.failed());
    TEST_ASSERT(server.last_error().empty());

    std::uint32_t stream_id = 0U;
    TEST_ASSERT(!server.open_stream(&stream_id));
    TEST_ASSERT(!server.ping(1U));
}

void test_envelope_round_trip() {
    using remote_exec::contract::MessageKind;

    const std::vector<std::uint8_t> hello_body = string_bytes("{}");
    const std::vector<std::uint8_t> hello = encode_envelope(MessageKind::Hello, hello_body);
    TEST_ASSERT_EQ((hello.size()), (4U));
    TEST_ASSERT_EQ((hello[0]), (0x03U));
    TEST_ASSERT_EQ((hello[1]), (0x01U));
    TEST_ASSERT_EQ((hello[2]), ('{'));
    TEST_ASSERT_EQ((hello[3]), ('}'));

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    std::size_t consumed = 0U;
    TEST_ASSERT(decode_envelope(hello, &kind, &body, &consumed));
    TEST_ASSERT_EQ((kind), (MessageKind::Hello));
    TEST_ASSERT_EQ((body), (hello_body));
    TEST_ASSERT_EQ((consumed), (hello.size()));

    const std::vector<std::uint8_t> raw(200U, 0x5aU);
    const std::vector<std::uint8_t> frame = encode_envelope(MessageKind::RawData, raw);
    TEST_ASSERT_EQ((frame.size()), (203U));
    TEST_ASSERT_EQ((frame[0]), (0xc9U));
    TEST_ASSERT_EQ((frame[1]), (0x01U));
    TEST_ASSERT(decode_envelope(frame, &kind, &body, &consumed));
    TEST_ASSERT_EQ((kind), (MessageKind::RawData));
    TEST_ASSERT_EQ((body), (raw));
    TEST_ASSERT_EQ((consumed), (frame.size()));
}

void test_envelope_rejects() {
    using remote_exec::contract::MessageKind;

    MessageKind kind = MessageKind::Error;
    std::vector<std::uint8_t> body;
    std::size_t consumed = 0U;

    const std::vector<std::uint8_t> empty;
    TEST_ASSERT(!decode_envelope(empty, &kind, &body, &consumed));

    const std::vector<std::uint8_t> zero_length(1U, 0x00U);
    TEST_ASSERT(!decode_envelope(zero_length, &kind, &body, &consumed));

    const std::vector<std::uint8_t> unknown = {0x02U, 0xfeU, 0x00U};
    TEST_ASSERT(!decode_envelope(unknown, &kind, &body, &consumed));

    const std::vector<std::uint8_t> truncated = {0x05U, 0x01U, 0x00U};
    TEST_ASSERT(!decode_envelope(truncated, &kind, &body, &consumed));

    std::vector<std::uint8_t> oversized;
    append_varint(
        &oversized,
        static_cast<std::uint64_t>(remote_exec::contract::limits::kMaxEnvelopeBytes) + 1U
    );
    oversized.push_back(0x01U);
    TEST_ASSERT(!decode_envelope(oversized, &kind, &body, &consumed));

    const std::vector<std::uint8_t> too_large_body(
        static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes),
        0x00U
    );
    TEST_ASSERT(encode_envelope(MessageKind::RawData, too_large_body).empty());
}

void test_envelope_every_byte_boundary() {
    for (unsigned int id = 0U; id < 256U; ++id) {
        remote_exec::contract::MessageKind expected;
        if (!remote_exec::contract::message_kind_from_id(
                static_cast<std::uint8_t>(id),
                &expected
            )) {
            continue;
        }
        for (const std::size_t length : {0U, 1U, 200U}) {
            const std::vector<std::uint8_t> payload(length, 0x5aU);
            const auto encoded = encode_envelope(expected, payload);
            for (std::size_t cut = 0U; cut < encoded.size(); ++cut) {
                auto kind = remote_exec::contract::MessageKind::Error;
                std::vector<std::uint8_t> body(1U, 0xccU);
                std::size_t consumed = 12345U;
                std::vector<std::uint8_t> input(encoded.begin(), encoded.begin() + cut);
                TEST_ASSERT_EQ(
                    (decode_envelope_status(input, &kind, &body, &consumed)),
                    (EnvelopeStatus::Truncated)
                );
                TEST_ASSERT_EQ((body), (std::vector<std::uint8_t>(1U, 0xccU)));
                TEST_ASSERT_EQ((consumed), (12345U));
                input.insert(input.end(), encoded.begin() + cut, encoded.end());
                input.insert(input.end(), encoded.begin(), encoded.end());
                TEST_ASSERT_EQ(
                    (decode_envelope_status(input, &kind, &body, &consumed)),
                    (EnvelopeStatus::Ok)
                );
                TEST_ASSERT(kind == expected && body == payload && consumed == encoded.size());
                input.erase(input.begin(), input.begin() + consumed);
                TEST_ASSERT_EQ(
                    (decode_envelope_status(input, &kind, &body, &consumed)),
                    (EnvelopeStatus::Ok)
                );
                TEST_ASSERT(kind == expected && body == payload && consumed == encoded.size());
            }
        }
    }
}

void test_yamux_receive_moves_owned_payload_and_survives_next_input() {
    const std::vector<std::uint8_t> payload(1024U, 'v');
    auto header = make_header(YAMUX_VERSION, 0U, FLAG_SYN, 1U, payload.size());
    auto wire = header;
    wire.insert(wire.end(), payload.begin(), payload.end());
    const auto address = wire.data();
    Connection server(Mode::Server);
    server.on_input(OwnedBytes(std::move(wire)));
    auto events = server.take_events();
    Event* output = nullptr;
    for (auto& event : events)
        if (event.type == EventType::StreamData)
            output = &event;
    TEST_ASSERT(output && output->data.front().data == address + YAMUX_HEADER_LEN);
    server.on_input(OwnedBytes(make_header(YAMUX_VERSION, 2U, FLAG_SYN, 0U, 42U)));
    TEST_ASSERT_EQ((output->data.flatten()), (payload));
    for (std::size_t cut = 0U; cut < header.size() + payload.size(); ++cut) {
        auto encoded = header;
        encoded.insert(encoded.end(), payload.begin(), payload.end());
        Connection split(Mode::Server);
        split.on_input(
            OwnedBytes(std::vector<std::uint8_t>(encoded.begin(), encoded.begin() + cut))
        );
        split.on_input(OwnedBytes(std::vector<std::uint8_t>(encoded.begin() + cut, encoded.end())));
        auto produced = split.take_events();
        const auto found = find_event(produced, EventType::StreamData, 1U);
        TEST_ASSERT(found && found->data.flatten() == payload && !split.failed());
    }
}

void test_short_reads_reuse_scratch_and_full_reads_move_their_backing() {
    std::vector<std::uint8_t> scratch(16384U, 'a');
    const auto address = scratch.data();
    auto first = OwnedBytes::from_read(scratch, 13U);
    TEST_ASSERT(scratch.data() == address && scratch.size() == 16384U);
    TEST_ASSERT(first.size() == 13U && first.retained_size() <= 64U);
    TEST_ASSERT_NE((first.front().data), (address));
    std::fill(scratch.begin(), scratch.end(), 'b');
    auto second = OwnedBytes::from_read(scratch, 1024U);
    TEST_ASSERT(scratch.data() == address && scratch.size() == 16384U);
    std::fill(scratch.begin(), scratch.end(), 'c');
    auto full = OwnedBytes::from_read(scratch, 16000U);
    TEST_ASSERT(full.front().data == address && full.size() == 16000U);
    TEST_ASSERT_EQ((first.flatten()), (std::vector<std::uint8_t>(13U, 'a')));
    TEST_ASSERT_EQ((second.flatten()), (std::vector<std::uint8_t>(1024U, 'b')));
    TEST_ASSERT_EQ((full.flatten()), (std::vector<std::uint8_t>(16000U, 'c')));
}

void test_delayed_small_frames_do_not_pin_independent_read_slabs() {
    Connection server(Mode::Server);
    std::vector<OwnedBytes> delayed;
    std::size_t retained = 0U;
    // Supply the old read handoff's oversized backing directly, so this also
    // exercises queue handoff independently of the new short-read fast path.
    for (std::uint32_t index = 0U; index < 512U; ++index) {
        const auto header = make_header(YAMUX_VERSION, 0U, FLAG_SYN, index * 2U + 1U, 1U);
        std::vector<std::uint8_t> read(16384U, 'x');
        std::copy(header.begin(), header.end(), read.begin());
        read.resize(header.size() + 1U);
        server.on_input(OwnedBytes(std::move(read)));
        TEST_ASSERT(!server.failed());
        for (auto& event : server.take_events()) {
            if (event.type == EventType::StreamData) {
                retained += event.data.retained_size();
                delayed.push_back(std::move(event.data));
            }
        }
        server.take_output_frames();
    }
    TEST_ASSERT_EQ((delayed.size()), (512U));
    TEST_ASSERT(retained <= 64U * 1024U);
    for (const auto& bytes : delayed)
        TEST_ASSERT(bytes.size() == 1U && bytes.front().data[0] == 'x');
}

void test_mixed_read_preserves_large_payload_and_detaches_small_tail() {
    const auto large_header = make_header(YAMUX_VERSION, 0U, FLAG_SYN, 1U, 15000U);
    const auto small_header = make_header(YAMUX_VERSION, 0U, FLAG_SYN, 3U, 1U);
    std::vector<std::uint8_t> read(16384U, 'v');
    std::copy(large_header.begin(), large_header.end(), read.begin());
    const auto small_at = large_header.size() + 15000U;
    std::copy(small_header.begin(), small_header.end(), read.begin() + small_at);
    read[small_at + small_header.size()] = 's';
    read.resize(small_at + small_header.size() + 1U);
    const auto address = read.data();
    Connection server(Mode::Server);
    server.on_input(OwnedBytes(std::move(read)));
    auto events = server.take_events();
    auto large = find_event(events, EventType::StreamData, 1U);
    auto small = find_event(events, EventType::StreamData, 3U);
    TEST_ASSERT(large && small);
    TEST_ASSERT_EQ((large->data.front().data), (address + large_header.size()));
    TEST_ASSERT_EQ((large->data.size()), (15000U));
    TEST_ASSERT(small->data.front().data[0] == 's' && small->data.retained_size() <= 64U);
    auto delayed = small->data.slice(0U, 1U);
    events.clear();
    TEST_ASSERT_EQ((delayed.flatten()), (std::vector<std::uint8_t>(1U, 's')));

    // An incomplete next header has the same lifetime requirement even before
    // it can be delivered as a payload event.
    OwnedByteQueue queue;
    std::vector<std::uint8_t> packed(16384U, 'h');
    queue.append(OwnedBytes(std::move(packed)));
    auto complete = queue.take(16383U);
    auto header_tail = queue.take_all();
    TEST_ASSERT_EQ((complete.size()), (16383U));
    TEST_ASSERT(header_tail.size() == 1U && header_tail.retained_size() <= 64U);
    complete.clear();
    TEST_ASSERT_EQ((header_tail.front().data[0]), ('h'));
}

void test_owned_frames_keep_payload_storage_until_the_last_slice() {
    Connection connection(Mode::Client);
    std::uint32_t id;
    TEST_ASSERT(connection.open_stream(&id));
    connection.take_output_frames();
    std::vector<std::uint8_t> source(65536U, 's');
    const auto address = source.data();
    OwnedBytes bytes(std::move(source));
    TEST_ASSERT_EQ((bytes.front().data), (address));
    bool released = false;
    struct Release {
        explicit Release(bool* value) : released(value) {}
        ~Release() { *released = true; }
        bool* released;
    };
    bytes.retain(std::make_shared<Release>(&released));
    TEST_ASSERT(connection.write_stream(id, bytes, 16384U));
    TEST_ASSERT_EQ((bytes.front().data), (address + 16384U));
    auto frames = connection.take_output_frames();
    TEST_ASSERT_EQ((frames.size()), (1U));
    TEST_ASSERT_EQ((frames.front().body.front().data), (address));
    TEST_ASSERT_EQ((frames.front().body.size()), (16384U));
    bytes.clear();
    TEST_ASSERT(!released);
    auto last = frames.front().body.slice(16383U, 1U);
    frames.clear();
    // Ingress compaction must not discard an existing output charge or its
    // release owner, even when only one byte of that backing remains visible.
    last.compact_ingress();
    TEST_ASSERT(!released);
    TEST_ASSERT(last.front().data == address + 16383U && last.front().data[0] == 's');
    last.clear();
    TEST_ASSERT(released);
}

void test_owned_bytes_inline_slice_and_multipart_append() {
    OwnedBytes source(std::string("abcdef"));
    const auto source_data = source.front().data;
    auto first = source.slice(0U, 2U);
    auto second = source.slice(2U, 2U);
    TEST_ASSERT(first.contiguous() && second.contiguous());
    TEST_ASSERT_EQ((first.front().data), (source_data));
    first.append(std::move(second));
    TEST_ASSERT(first.contiguous());
    TEST_ASSERT_EQ((first.flatten()), (std::vector<std::uint8_t>({'a', 'b', 'c', 'd'})));

    OwnedBytes multipart;
    multipart.append(OwnedBytes(std::string("left")));
    multipart.append(OwnedBytes(std::string("right")));
    multipart.append(OwnedBytes(std::string("!")));
    TEST_ASSERT(!multipart.contiguous());
    TEST_ASSERT_EQ((multipart.size()), (10U));
    TEST_ASSERT_EQ(
        (multipart.flatten()),
        (std::vector<std::uint8_t>({'l', 'e', 'f', 't', 'r', 'i', 'g', 'h', 't', '!'}))
    );
    auto middle = multipart.slice(2U, 5U);
    TEST_ASSERT_EQ((middle.flatten()), (std::vector<std::uint8_t>({'f', 't', 'r', 'i', 'g'})));
    multipart.consume(4U);
    TEST_ASSERT_EQ(
        (multipart.flatten()),
        (std::vector<std::uint8_t>({'r', 'i', 'g', 'h', 't', '!'}))
    );
    multipart.clear();
    TEST_ASSERT(multipart.empty());
    multipart.append(OwnedBytes(std::string("reused")));
    TEST_ASSERT(multipart.contiguous());
    TEST_ASSERT_EQ(
        (multipart.flatten()),
        (std::vector<std::uint8_t>({'r', 'e', 'u', 's', 'e', 'd'}))
    );
}

void test_tiny_reads_use_one_frame_assembly() {
    using remote_exec::contract::MessageKind;
    const std::vector<std::uint8_t> payload(65536U, 0x5aU);
    const auto encoded = encode_envelope(MessageKind::RawData, payload);
    EnvelopeReader reader;
    Envelope message;
    for (std::size_t offset = 0U; offset < encoded.size(); ++offset) {
        TEST_ASSERT(reader.append(OwnedBytes(std::vector<std::uint8_t>(1U, encoded[offset]))));
        const auto status = reader.next(0U, &message);
        TEST_ASSERT_EQ(
            (status),
            ((offset + 1U == encoded.size() ? EnvelopeStatus::Ok : EnvelopeStatus::Truncated))
        );
    }
    TEST_ASSERT(message.body.contiguous());
    TEST_ASSERT_EQ((message.body.flatten()), (payload));
    // The same stream-private ingress rule applies when business work delays
    // parsing: tiny reads form blocks, not one shared-owner node per byte.
    EnvelopeReader queued;
    for (const auto byte : encoded)
        TEST_ASSERT(queued.append(OwnedBytes(std::vector<std::uint8_t>(1U, byte))));
    TEST_ASSERT_EQ((queued.next(0U, &message)), (EnvelopeStatus::Ok));
    std::size_t fragments = 0U;
    message.body.for_each([&](ByteView) { ++fragments; });
    TEST_ASSERT(fragments <= 6U);
    TEST_ASSERT_EQ((message.body.flatten()), (payload));
}

void test_stream_reader_preserves_partial_frames_and_owned_body() {
    using remote_exec::contract::MessageKind;
    const std::vector<std::uint8_t> payload(257U, 0xa5U);
    const auto encoded = encode_envelope(MessageKind::RawData, payload);
    for (std::size_t cut = 0U; cut < encoded.size(); ++cut) {
        EnvelopeReader reader;
        Envelope message;
        TEST_ASSERT(reader.append(
            OwnedBytes(std::vector<std::uint8_t>(encoded.begin(), encoded.begin() + cut))
        ));
        TEST_ASSERT_EQ((reader.next(0U, &message)), (EnvelopeStatus::Truncated));
        TEST_ASSERT_EQ((reader.size()), (cut));
        auto rest = std::vector<std::uint8_t>(encoded.begin() + cut, encoded.end());
        rest.insert(rest.end(), encoded.begin(), encoded.begin() + 3U);
        TEST_ASSERT(reader.append(OwnedBytes(std::move(rest))));
        TEST_ASSERT_EQ((reader.next(0U, &message)), (EnvelopeStatus::Ok));
        TEST_ASSERT(message.kind == MessageKind::RawData && message.body.flatten() == payload);
        TEST_ASSERT_EQ((reader.size()), (3U));
        const auto saved = message.body.front().data;
        TEST_ASSERT_EQ((reader.next(0U, &message)), (EnvelopeStatus::Truncated));
        TEST_ASSERT(reader.append(
            OwnedBytes(std::vector<std::uint8_t>(encoded.begin() + 3U, encoded.end()))
        ));
        TEST_ASSERT(message.body.front().data == saved && message.body.flatten() == payload);
        TEST_ASSERT_EQ((reader.next(0U, &message)), (EnvelopeStatus::Ok));
        TEST_ASSERT(message.body.flatten() == payload && reader.empty());
    }
    EnvelopeReader reader;
    auto input = encoded;
    const auto address = input.data();
    TEST_ASSERT(reader.append(OwnedBytes(std::move(input))));
    Envelope message;
    TEST_ASSERT_EQ((reader.next(0U, &message)), (EnvelopeStatus::Ok));
    TEST_ASSERT_EQ((message.body.front().data), (address + encoded.size() - payload.size()));
    reader.clear();
    TEST_ASSERT_EQ((message.body.flatten()), (payload));
}

void test_noncanonical_and_overflowed_lengths() {
    for (const auto& bytes : std::vector<std::vector<std::uint8_t>>{
             {0x81U, 0x00U, 0x01U},
             {0x83U, 0x00U, 0x01U, '{', '}'},
             {0x81U, 0x80U, 0x80U, 0x80U, 0x80U, 0x80U, 0x80U, 0x80U, 0x80U, 0x02U},
             std::vector<std::uint8_t>(10U, 0x80U)
         }) {
        auto kind = remote_exec::contract::MessageKind::Error;
        std::vector<std::uint8_t> body;
        std::size_t consumed = 0U;
        TEST_ASSERT_EQ(
            (decode_envelope_status(bytes, &kind, &body, &consumed)),
            (EnvelopeStatus::Invalid)
        );
    }
}

} // namespace

#include "test_receive_input.h"

int main() {
    TEST_SUITE("yamux");
    run_receive_input_tests();
    test_short_reads_reuse_scratch_and_full_reads_move_their_backing();
    test_delayed_small_frames_do_not_pin_independent_read_slabs();
    test_mixed_read_preserves_large_payload_and_detaches_small_tail();
    test_yamux_receive_moves_owned_payload_and_survives_next_input();
    test_owned_frames_keep_payload_storage_until_the_last_slice();
    test_owned_bytes_inline_slice_and_multipart_append();
    test_tiny_reads_use_one_frame_assembly();
    test_stream_reader_preserves_partial_frames_and_owned_body();
    test_header_round_trip();
    test_owned_bytes_copy_from_an_offset_view();
    test_header_rejects();
    test_handshake_and_bidirectional_data();
    test_send_window_exhaustion();
    test_reset();
    test_ping_pong();
    test_stream_id_parity();
    test_max_streams();
    test_protocol_errors();
    test_go_away();
    test_data_after_fin_is_rejected_and_other_half_remains_writable();
    test_envelope_round_trip();
    test_envelope_rejects();
    test_envelope_every_byte_boundary();
    test_noncanonical_and_overflowed_lengths();
    return 0;
}

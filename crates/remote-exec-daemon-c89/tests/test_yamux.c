#include <stdio.h>
#include <string.h>

#include "rex/rex_yamux.h"

static int failures;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures; \
        } \
    } while (0)

static void make_header(
    rex_u8 out[REX_YAMUX_HEADER_LEN],
    rex_u8 type,
    rex_u16 flags,
    rex_u32 stream_id,
    rex_u32 length
)
{
    rex_yamux_header header;
    header.version = REX_YAMUX_VERSION;
    header.type = type;
    header.flags = flags;
    header.stream_id = stream_id;
    header.length = length;
    rex_yamux_encode_header(out, &header);
}

static rex_result
feed_yamux(rex_yamux *connection, const rex_u8 *data, rex_size len, rex_error *err)
{
    while (len != 0U) {
        rex_u8 *dst = NULL;
        rex_size capacity = 0U;
        rex_result result = rex_yamux_input_reserve(connection, &dst, &capacity, err);

        if (result != REX_OK)
            return result;
        if (capacity > len)
            capacity = len;
        memcpy(dst, data, capacity);
        result = rex_yamux_input_commit(connection, capacity, err);
        if (result != REX_OK)
            return result;
        data += capacity;
        len -= capacity;
    }
    return REX_OK;
}

static void pump(rex_yamux *from, rex_yamux *to)
{
    rex_buf out;
    rex_result result;

    rex_buf_init(&out);
    result = rex_yamux_take_output(from, &out, NULL);
    CHECK(result == REX_OK);
    if (out.len != 0U) {
        result = feed_yamux(to, out.data, out.len, NULL);
        CHECK(result == REX_OK);
    }
    rex_buf_free(&out);
}

static void test_header(void)
{
    rex_u8 encoded[REX_YAMUX_HEADER_LEN];
    static const rex_u8 expected[REX_YAMUX_HEADER_LEN] =
        {0x00U, 0x00U, 0x00U, 0x0FU, 0x01U, 0x02U, 0x03U, 0x04U, 0x00U, 0x00U, 0x12U, 0x34U};
    rex_yamux_header header;
    rex_yamux_header decoded;

    header.version = REX_YAMUX_VERSION;
    header.type = REX_YAMUX_DATA;
    header.flags =
        REX_YAMUX_FLAG_SYN | REX_YAMUX_FLAG_ACK | REX_YAMUX_FLAG_FIN | REX_YAMUX_FLAG_RST;
    header.stream_id = 0x01020304U;
    header.length = 0x00001234U;
    rex_yamux_encode_header(encoded, &header);
    CHECK(memcmp(encoded, expected, sizeof(expected)) == 0);
    CHECK(
        rex_yamux_decode_header(encoded, sizeof(encoded), 16384U, &decoded) == REX_YAMUX_HEADER_OK
    );
    CHECK(decoded.version == REX_YAMUX_VERSION);
    CHECK(decoded.type == REX_YAMUX_DATA);
    CHECK(decoded.flags == header.flags);
    CHECK(decoded.stream_id == header.stream_id);
    CHECK(decoded.length == header.length);

    encoded[0] = 1U;
    CHECK(
        rex_yamux_decode_header(encoded, sizeof(encoded), 16384U, &decoded)
        == REX_YAMUX_HEADER_BAD_VERSION
    );
    encoded[0] = REX_YAMUX_VERSION;
    encoded[1] = 4U;
    CHECK(
        rex_yamux_decode_header(encoded, sizeof(encoded), 16384U, &decoded)
        == REX_YAMUX_HEADER_BAD_TYPE
    );
    encoded[1] = REX_YAMUX_DATA;
    encoded[8] = 0x00U;
    encoded[9] = 0x00U;
    encoded[10] = 0x40U;
    encoded[11] = 0x01U;
    CHECK(
        rex_yamux_decode_header(encoded, sizeof(encoded), 16384U, &decoded)
        == REX_YAMUX_HEADER_DATA_TOO_LARGE
    );
    CHECK(rex_yamux_decode_header(encoded, 11U, 16384U, &decoded) == REX_YAMUX_HEADER_TRUNCATED);
}

static rex_yamux *make_peer(rex_yamux_mode mode, const rex_yamux_config *config)
{
    rex_yamux *peer = rex_yamux_create(mode, config, NULL);
    CHECK(peer != NULL);
    return peer;
}

#if defined(REX_YAMUX_TEST)
static rex_result
consume_one_byte(rex_yamux *connection, rex_u32 stream_id, rex_u8 value, rex_error *err)
{
    rex_u8 frame[REX_YAMUX_HEADER_LEN + 1U];
    rex_yamux_event event;

    make_header(frame, REX_YAMUX_DATA, 0U, stream_id, 1U);
    frame[REX_YAMUX_HEADER_LEN] = value;
    if (feed_yamux(connection, frame, sizeof(frame), err) != REX_OK)
        return REX_ERR_INVALID;
    if (!rex_yamux_next_event(connection, &event)) {
        rex_error_set(err, REX_ERR_INTERNAL, "missing yamux DATA event");
        return REX_ERR_INTERNAL;
    }
    if (event.type != REX_YAMUX_EV_STREAM_DATA || event.stream_id != stream_id) {
        rex_yamux_event_release(&event);
        rex_error_set(err, REX_ERR_INTERNAL, "unexpected yamux event");
        return REX_ERR_INTERNAL;
    }
    rex_yamux_event_release(&event);
    return rex_yamux_consume_stream(connection, stream_id, 1U, err);
}

static void test_frame_allocation_failure(void)
{
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_yamux_frame frame;
    rex_yamux_header header;
    rex_error error;
    unsigned index;

    for (index = 0U; index < 8U; ++index)
        CHECK(rex_yamux_ping(server, index, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 8U * REX_YAMUX_HEADER_LEN);
    rex_error_clear(&error);
    rex_yamux_test_fail_frames(1);
    CHECK(rex_yamux_ping(server, 8U, &error) == REX_ERR_NOMEM);
    CHECK(strcmp(error.message, "yamux frame allocation failed") == 0);
    CHECK(!rex_yamux_failed(server));
    CHECK(rex_yamux_output_bytes(server) == 8U * REX_YAMUX_HEADER_LEN);
    rex_yamux_test_fail_frames(0);
    CHECK(rex_yamux_ping(server, 8U, &error) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 9U * REX_YAMUX_HEADER_LEN);
    for (index = 0U; index < 9U; ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), 16384U, &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_PING && header.length == index);
        rex_yamux_frame_release(&frame);
    }
    CHECK(rex_yamux_output_bytes(server) == 0U);
    rex_yamux_destroy(server);
    rex_yamux_test_fail_frames(0);
}

static void test_pending_allocation_failure(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u32 ids[9];
    rex_u32 index;
    rex_error error;
    rex_yamux_frame frame;
    rex_yamux_header header;

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    config.max_streams = REX_ARRAY_SIZE(ids);
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    for (index = 0U; index < REX_ARRAY_SIZE(ids); ++index)
        CHECK(rex_yamux_open_stream(server, &ids[index], NULL) == REX_OK);
    rex_yamux_discard_output(server);
    for (index = 0U; index < 8U; ++index)
        CHECK(consume_one_byte(server, ids[index], (rex_u8)index, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 8U * REX_YAMUX_HEADER_LEN);

    rex_error_clear(&error);
    rex_yamux_test_fail_pending(1);
    CHECK(consume_one_byte(server, ids[8], 8U, &error) == REX_ERR_NOMEM);
    rex_yamux_test_fail_pending(0);
    CHECK(error.code == REX_ERR_NOMEM);
    CHECK(strcmp(error.message, "yamux pending update allocation failed") == 0);
    CHECK(!rex_yamux_failed(server));
    CHECK(rex_yamux_stream_count(server) == REX_ARRAY_SIZE(ids));
    CHECK(rex_yamux_output_bytes(server) == 8U * REX_YAMUX_HEADER_LEN);

    /* The failed update remains attached to its stream and is retried with
       the next consumed byte instead of disappearing. */
    CHECK(consume_one_byte(server, ids[8], 9U, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 9U * REX_YAMUX_HEADER_LEN);
    for (index = 0U; index < REX_ARRAY_SIZE(ids); ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), 16384U, &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_WINDOW_UPDATE);
        CHECK(header.stream_id == ids[index]);
        CHECK(header.length == (index == 8U ? 2U : 1U));
        rex_yamux_frame_release(&frame);
    }
    CHECK(!rex_yamux_next_frame(server, &frame));
    rex_yamux_destroy(server);
    rex_yamux_test_fail_pending(0);
}

static void test_pending_queue_compaction(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u32 ids[9];
    rex_u32 index;
    rex_yamux_frame frame;
    rex_yamux_header header;

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    config.max_streams = REX_ARRAY_SIZE(ids);
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    for (index = 0U; index < REX_ARRAY_SIZE(ids); ++index)
        CHECK(rex_yamux_open_stream(server, &ids[index], NULL) == REX_OK);
    rex_yamux_discard_output(server);
    for (index = 0U; index < 8U; ++index)
        CHECK(consume_one_byte(server, ids[index], (rex_u8)index, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 8U * REX_YAMUX_HEADER_LEN);

    for (index = 0U; index < 4U; ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), 16384U, &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_WINDOW_UPDATE && header.stream_id == ids[index]);
        rex_yamux_frame_release(&frame);
    }
    CHECK(rex_yamux_output_bytes(server) == 4U * REX_YAMUX_HEADER_LEN);

    CHECK(consume_one_byte(server, ids[8], 8U, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 5U * REX_YAMUX_HEADER_LEN);
    for (index = 4U; index < REX_ARRAY_SIZE(ids); ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), 16384U, &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_WINDOW_UPDATE && header.stream_id == ids[index]);
        CHECK(header.length == 1U);
        rex_yamux_frame_release(&frame);
    }
    CHECK(rex_yamux_output_bytes(server) == 0U);
    CHECK(!rex_yamux_next_frame(server, &frame));
    rex_yamux_destroy(server);
}
#endif

static void test_establish_stream(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u32 stream_id = 0U;
    rex_buf syn;
    rex_buf ack;
    rex_yamux_event event;
    rex_yamux_header header;

    CHECK(rex_yamux_open_stream(client, &stream_id, NULL) == REX_OK);
    CHECK(stream_id == 1U);
    CHECK(rex_yamux_has_stream(client, stream_id));

    rex_buf_init(&syn);
    CHECK(rex_yamux_take_output(client, &syn, NULL) == REX_OK);
    CHECK(syn.len == REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_decode_header(syn.data, syn.len, 16384U, &header) == REX_YAMUX_HEADER_OK);
    CHECK(header.type == REX_YAMUX_DATA);
    CHECK(header.flags == REX_YAMUX_FLAG_SYN);
    CHECK(header.stream_id == stream_id);
    CHECK(feed_yamux(server, syn.data, syn.len, NULL) == REX_OK);
    rex_buf_free(&syn);

    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_OPENED);
    CHECK(event.stream_id == stream_id);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_has_stream(server, stream_id));

    rex_buf_init(&ack);
    CHECK(rex_yamux_take_output(server, &ack, NULL) == REX_OK);
    CHECK(ack.len == REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_decode_header(ack.data, ack.len, 16384U, &header) == REX_YAMUX_HEADER_OK);
    CHECK(header.type == REX_YAMUX_WINDOW_UPDATE);
    CHECK(header.flags == REX_YAMUX_FLAG_ACK);
    CHECK(header.stream_id == stream_id);
    CHECK(feed_yamux(client, ack.data, ack.len, NULL) == REX_OK);
    rex_buf_free(&ack);
    CHECK(rex_yamux_next_event(client, &event) == 0);

    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}

static void test_data_and_fin(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u32 stream_id = 0U;
    rex_size accepted = 0U;
    rex_yamux_event event;

    CHECK(rex_yamux_open_stream(client, &stream_id, NULL) == REX_OK);
    pump(client, server);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_OPENED);
    rex_yamux_event_release(&event);
    pump(server, client);

    CHECK(
        rex_yamux_write_stream(client, stream_id, (const rex_u8 *)"hello", 5U, &accepted, NULL)
        == REX_OK
    );
    CHECK(accepted == 5U);
    CHECK(rex_yamux_send_window(client, stream_id) == REX_YAMUX_INITIAL_WINDOW - 5U);
    pump(client, server);

    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
    CHECK(event.stream_id == stream_id);
    CHECK(event.len == 5U);
    CHECK(memcmp(event.data, "hello", 5U) == 0);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_recv_window(server, stream_id) == REX_YAMUX_INITIAL_WINDOW - 5U);
    CHECK(rex_yamux_consume_stream(server, stream_id, 5U, NULL) == REX_OK);

    CHECK(rex_yamux_finish_stream(client, stream_id, NULL) == REX_OK);
    pump(client, server);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_CLOSED);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_finish_stream(server, stream_id, NULL) == REX_OK);
    pump(server, client);
    CHECK(rex_yamux_next_event(client, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_CLOSED);
    rex_yamux_event_release(&event);
    CHECK(!rex_yamux_has_stream(client, stream_id));
    CHECK(!rex_yamux_has_stream(server, stream_id));

    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}

static void test_late_data_after_close(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u32 stream_id = 0U;
    rex_size accepted = 0U;
    rex_yamux_event event;

    CHECK(rex_yamux_open_stream(client, &stream_id, NULL) == REX_OK);
    pump(client, server);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_OPENED);
    rex_yamux_event_release(&event);
    pump(server, client);

    /* The server closes its send half first. */
    CHECK(rex_yamux_finish_stream(server, stream_id, NULL) == REX_OK);
    pump(server, client);
    CHECK(rex_yamux_next_event(client, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_CLOSED);
    rex_yamux_event_release(&event);

    /* The client's send half stays open: data plus FIN retire the stream
       on the server while the data event is still queued. */
    CHECK(
        rex_yamux_write_stream(client, stream_id, (const rex_u8 *)"late", 4U, &accepted, NULL)
        == REX_OK
    );
    CHECK(accepted == 4U);
    CHECK(rex_yamux_finish_stream(client, stream_id, NULL) == REX_OK);
    pump(client, server);

    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
    CHECK(event.len == 4U);
    rex_yamux_event_release(&event);
    CHECK(!rex_yamux_has_stream(server, stream_id));

    /* Late credits and resets for a retired stream are not errors. */
    CHECK(rex_yamux_consume_stream(server, stream_id, 4U, NULL) == REX_OK);
    CHECK(rex_yamux_reset_stream(server, stream_id, NULL) == REX_OK);

    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}

static void test_window_update(void)
{
    rex_yamux_config config;
    rex_yamux *client;
    rex_yamux *server;
    rex_u32 stream_id = 0U;
    rex_size accepted = 0U;
    rex_yamux_event event;
    rex_u8 data[4096];

    rex_yamux_default_config(&config);
    config.initial_window = 8192U;
    config.max_frame_data = 1024U;
    config.max_output_bytes = 65536U;
    client = make_peer(REX_YAMUX_MODE_CLIENT, &config);
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    CHECK(rex_yamux_open_stream(client, &stream_id, NULL) == REX_OK);
    pump(client, server);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    rex_yamux_event_release(&event);
    pump(server, client);

    memset(data, 0x5A, sizeof(data));
    CHECK(rex_yamux_write_stream(client, stream_id, data, sizeof(data), &accepted, NULL) == REX_OK);
    CHECK(accepted == sizeof(data));
    CHECK(rex_yamux_send_window(client, stream_id) == 4096U);
    pump(client, server);
    {
        rex_size received = 0U;
        while (received < sizeof(data)) {
            CHECK(rex_yamux_next_event(server, &event) == 1);
            CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
            CHECK(event.len == 1024U);
            received += event.len;
            rex_yamux_event_release(&event);
        }
        CHECK(received == sizeof(data));
    }
    CHECK(rex_yamux_consume_stream(server, stream_id, sizeof(data), NULL) == REX_OK);
    CHECK(rex_yamux_recv_window(server, stream_id) == 8192U);
    pump(server, client);
    CHECK(rex_yamux_send_window(client, stream_id) == 8192U);

    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}

static void test_pending_accounting(void)
{
    rex_yamux_config config;
    rex_yamux *client;
    rex_yamux *server;
    rex_u32 ids[2];
    rex_u32 index;
    rex_size accepted = 0U;
    rex_yamux_event event;
    rex_yamux_frame frame;
    rex_u8 data[64];
    rex_buf out;

    rex_yamux_default_config(&config);
    config.initial_window = 64U;
    config.max_frame_data = 16U;
    config.max_output_bytes = 65536U;
    client = make_peer(REX_YAMUX_MODE_CLIENT, &config);
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    memset(data, 0x33, sizeof(data));

    for (index = 0U; index < 2U; ++index) {
        CHECK(rex_yamux_open_stream(client, &ids[index], NULL) == REX_OK);
        pump(client, server);
        CHECK(rex_yamux_next_event(server, &event) == 1);
        CHECK(event.type == REX_YAMUX_EV_STREAM_OPENED);
        rex_yamux_event_release(&event);
        rex_buf_init(&out);
        CHECK(rex_yamux_take_output(server, &out, NULL) == REX_OK);
        rex_buf_free(&out);
        pump(server, client);
    }

    for (index = 0U; index < 2U; ++index) {
        rex_size received = 0U;

        CHECK(
            rex_yamux_write_stream(client, ids[index], data, sizeof(data), &accepted, NULL)
            == REX_OK
        );
        CHECK(accepted == sizeof(data));
        pump(client, server);
        while (received < sizeof(data)) {
            CHECK(rex_yamux_next_event(server, &event) == 1);
            CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
            received += event.len;
            rex_yamux_event_release(&event);
        }
        CHECK(rex_yamux_consume_stream(server, ids[index], sizeof(data), NULL) == REX_OK);
    }

    /* Two pending window updates are queued. Once one is consumed, only
       the remaining header may count against the output limit. */
    CHECK(rex_yamux_output_bytes(server) == 2U * REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_next_frame(server, &frame) == 1);
    rex_yamux_frame_release(&frame);
    CHECK(rex_yamux_output_bytes(server) == REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_next_frame(server, &frame) == 1);
    rex_yamux_frame_release(&frame);
    CHECK(rex_yamux_output_bytes(server) == 0U);

    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}

static void test_control_backpressure(void)
{
    rex_yamux_config config;
    rex_u8 data[32];
    rex_u8 input[REX_YAMUX_HEADER_LEN + sizeof(data)];
    rex_u32 id;
    rex_size accepted;
    rex_yamux_frame frame;
    rex_yamux_header header;
    unsigned resetting;

    memset(data, 0x5A, sizeof(data));
    rex_yamux_default_config(&config);
    config.initial_window = 64U;
    config.max_frame_data = sizeof(data);
    config.max_output_bytes = REX_YAMUX_HEADER_LEN + sizeof(data);
    config.max_streams = 1U;
    for (resetting = 0U; resetting < 2U; ++resetting) {
        rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, &config);

        CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
        rex_yamux_discard_output(client);
        CHECK(
            rex_yamux_write_stream(client, id, data, REX_SIZE_MAX, &accepted, NULL)
            == REX_ERR_INVALID
        );
        CHECK(accepted == 0U && !rex_yamux_failed(client));
        CHECK(rex_yamux_write_stream(client, id, data, sizeof(data), &accepted, NULL) == REX_OK);
        CHECK(accepted == sizeof(data));
        CHECK(rex_yamux_write_stream(client, id, data, 1U, &accepted, NULL) == REX_ERR_AGAIN);
        CHECK(accepted == 0U);
        CHECK(rex_yamux_send_window(client, id) == sizeof(data));
        CHECK(!rex_yamux_failed(client));
        CHECK(
            (resetting ? rex_yamux_reset_stream(client, id, NULL)
                       : rex_yamux_finish_stream(client, id, NULL))
            == REX_OK
        );
        CHECK(!rex_yamux_failed(client));
        CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_ERR_AGAIN);
        CHECK(rex_yamux_output_bytes(client) == config.max_output_bytes + REX_YAMUX_HEADER_LEN);
        CHECK(rex_yamux_next_frame(client, &frame));
        CHECK(frame.body_len == sizeof(data));
        CHECK(memcmp(frame.body, data, sizeof(data)) == 0);
        rex_yamux_frame_release(&frame);
        CHECK(rex_yamux_next_frame(client, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), sizeof(data), &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.flags == (resetting ? REX_YAMUX_FLAG_RST : REX_YAMUX_FLAG_FIN));
        rex_yamux_frame_release(&frame);
        CHECK(!rex_yamux_next_frame(client, &frame));
        if (resetting) {
            /* Closed slots remain occupied only until accepted headers leave. */
            CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
        }
        rex_yamux_destroy(client);
    }
    {
        rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, &config);

        CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
        rex_yamux_discard_output(client);
        make_header(input, REX_YAMUX_DATA, 0U, id, sizeof(data));
        memcpy(input + REX_YAMUX_HEADER_LEN, data, sizeof(data));
        CHECK(feed_yamux(client, input, sizeof(input), NULL) == REX_OK);
        CHECK(rex_yamux_write_stream(client, id, data, sizeof(data), &accepted, NULL) == REX_OK);
        CHECK(rex_yamux_consume_stream(client, id, sizeof(data), NULL) == REX_OK);
        CHECK(!rex_yamux_failed(client));
        CHECK(rex_yamux_recv_window(client, id) == config.initial_window);
        /* Re-consuming the same event cannot generate duplicate credit. */
        CHECK(rex_yamux_consume_stream(client, id, sizeof(data), NULL) == REX_OK);
        CHECK(rex_yamux_next_frame(client, &frame));
        CHECK(frame.body_len == sizeof(data));
        rex_yamux_frame_release(&frame);
        CHECK(rex_yamux_write_stream(client, id, data, 1U, &accepted, NULL) == REX_ERR_AGAIN);
        CHECK(rex_yamux_next_frame(client, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), sizeof(data), &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_WINDOW_UPDATE);
        CHECK(header.length == sizeof(data));
        rex_yamux_frame_release(&frame);
        CHECK(!rex_yamux_next_frame(client, &frame));
        CHECK(rex_yamux_write_stream(client, id, data, 1U, &accepted, NULL) == REX_OK);
        rex_yamux_destroy(client);
    }
}

static void test_control_input_saturation(void)
{
    rex_yamux_config config;
    rex_u8 input[40U * REX_YAMUX_HEADER_LEN];
    rex_yamux_frame frame;
    rex_yamux_event event;
    rex_yamux_header header;
    unsigned rejecting;

    rex_yamux_default_config(&config);
    config.max_frame_data = 32U;
    config.max_output_bytes = 44U;
    config.max_streams = 1U;
    for (rejecting = 0U; rejecting < 2U; ++rejecting) {
        rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, &config);
        rex_u32 id;
        unsigned fed = 0U;
        unsigned drained = 0U;
        unsigned index;

        if (rejecting) {
            CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
            rex_yamux_discard_output(server);
        }
        for (index = 0U; index < 40U; ++index)
            make_header(
                input + index * REX_YAMUX_HEADER_LEN,
                rejecting ? REX_YAMUX_DATA : REX_YAMUX_PING,
                REX_YAMUX_FLAG_SYN,
                rejecting ? 1U + index * 2U : 0U,
                rejecting ? 0U : index
            );
        while (fed < 40U) {
            rex_result result =
                feed_yamux(server, input + fed * REX_YAMUX_HEADER_LEN, REX_YAMUX_HEADER_LEN, NULL);

            if (result == REX_OK) {
                ++fed;
                continue;
            }
            CHECK(result == REX_ERR_AGAIN);
            CHECK(rex_yamux_input_blocked(server));
            CHECK(rex_yamux_output_bytes(server) <= 16U * REX_YAMUX_HEADER_LEN);
            CHECK(rex_yamux_next_frame(server, &frame));
            CHECK(
                rex_yamux_decode_header(frame.header, sizeof(frame.header), 32U, &header)
                == REX_YAMUX_HEADER_OK
            );
            CHECK(header.flags == (rejecting ? REX_YAMUX_FLAG_RST : REX_YAMUX_FLAG_ACK));
            CHECK(rejecting ? header.stream_id == 1U + drained * 2U : header.length == drained);
            rex_yamux_frame_release(&frame);
            ++drained;
        }
        while (drained < 40U) {
            CHECK(rex_yamux_next_frame(server, &frame));
            CHECK(
                rex_yamux_decode_header(frame.header, sizeof(frame.header), 32U, &header)
                == REX_YAMUX_HEADER_OK
            );
            CHECK(header.flags == (rejecting ? REX_YAMUX_FLAG_RST : REX_YAMUX_FLAG_ACK));
            CHECK(rejecting ? header.stream_id == 1U + drained * 2U : header.length == drained);
            rex_yamux_frame_release(&frame);
            ++drained;
        }
        CHECK(!rex_yamux_next_frame(server, &frame));
        CHECK(!rex_yamux_input_blocked(server));
        CHECK(!rex_yamux_failed(server));
        for (index = 0U; !rejecting && index < 40U; ++index) {
            CHECK(rex_yamux_next_event(server, &event));
            CHECK(event.type == REX_YAMUX_EV_PING);
            CHECK(event.ping_value == index);
            rex_yamux_event_release(&event);
        }
        CHECK(!rex_yamux_next_event(server, &event));
        rex_yamux_destroy(server);
    }
}

static void test_credit_before_more_control_input(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u8 input[40U * REX_YAMUX_HEADER_LEN];
    rex_yamux_frame frame;
    rex_yamux_header header;
    rex_u32 id;
    unsigned index;
    unsigned drained;

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(input, REX_YAMUX_DATA, 0U, id, 1U);
    input[REX_YAMUX_HEADER_LEN] = 'x';
    CHECK(feed_yamux(server, input, REX_YAMUX_HEADER_LEN + 1U, NULL) == REX_OK);
    for (index = 0U; index < 40U; ++index)
        make_header(
            input + index * REX_YAMUX_HEADER_LEN,
            REX_YAMUX_PING,
            REX_YAMUX_FLAG_SYN,
            0U,
            index
        );
    for (index = 0U; index < 16U; ++index)
        CHECK(
            feed_yamux(server, input + index * REX_YAMUX_HEADER_LEN, REX_YAMUX_HEADER_LEN, NULL)
            == REX_OK
        );
    /* Credit is queued while control input is already saturated. */
    CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
    {
        rex_result result =
            feed_yamux(server, input + 16U * REX_YAMUX_HEADER_LEN, REX_YAMUX_HEADER_LEN, NULL);

        CHECK(result == REX_OK || result == REX_ERR_AGAIN);
        CHECK(rex_yamux_input_blocked(server));
    }
    for (index = 0U; index < 16U; ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        CHECK(
            rex_yamux_decode_header(
                frame.header,
                sizeof(frame.header),
                config.max_frame_data,
                &header
            )
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_PING && header.length == index);
        rex_yamux_frame_release(&frame);
    }
    /* The remaining Pings must not replenish the FIFO ahead of receive credit
       queued while control input was already saturated. */
    CHECK(rex_yamux_next_frame(server, &frame));
    CHECK(
        rex_yamux_decode_header(frame.header, sizeof(frame.header), config.max_frame_data, &header)
        == REX_YAMUX_HEADER_OK
    );
    CHECK(header.type == REX_YAMUX_WINDOW_UPDATE);
    CHECK(header.stream_id == id && header.length == 1U);
    rex_yamux_frame_release(&frame);
    CHECK(rex_yamux_next_frame(server, &frame));
    CHECK(
        rex_yamux_decode_header(frame.header, sizeof(frame.header), config.max_frame_data, &header)
        == REX_YAMUX_HEADER_OK
    );
    CHECK(header.type == REX_YAMUX_PING && header.length == 16U);
    rex_yamux_frame_release(&frame);
    drained = 17U;
    for (index = 17U; index < 40U; ++index) {
        rex_result result;

        for (;;) {
            result = feed_yamux(
                server,
                input + index * REX_YAMUX_HEADER_LEN,
                REX_YAMUX_HEADER_LEN,
                NULL
            );
            if (result == REX_OK)
                break;
            CHECK(result == REX_ERR_AGAIN);
            CHECK(rex_yamux_next_frame(server, &frame));
            CHECK(
                rex_yamux_decode_header(
                    frame.header,
                    sizeof(frame.header),
                    config.max_frame_data,
                    &header
                )
                == REX_YAMUX_HEADER_OK
            );
            CHECK(header.type == REX_YAMUX_PING && header.length == drained);
            rex_yamux_frame_release(&frame);
            ++drained;
        }
    }
    while (rex_yamux_next_frame(server, &frame)) {
        CHECK(
            rex_yamux_decode_header(
                frame.header,
                sizeof(frame.header),
                config.max_frame_data,
                &header
            )
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_PING && header.length == drained);
        rex_yamux_frame_release(&frame);
        ++drained;
    }
    CHECK(drained == 40U);
    CHECK(!rex_yamux_input_blocked(server));
    CHECK(!rex_yamux_failed(server));
    rex_yamux_destroy(server);
}

static void test_rejected_id_control_ownership(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u8 input[REX_YAMUX_HEADER_LEN];
    rex_yamux_frame frame;
    rex_u32 local_id;
    unsigned index;

    rex_yamux_default_config(&config);
    config.max_streams = 1U;
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    CHECK(rex_yamux_open_stream(server, &local_id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(input, REX_YAMUX_DATA, REX_YAMUX_FLAG_SYN, 1U, 0U);
    CHECK(feed_yamux(server, input, sizeof(input), NULL) == REX_OK);
    /* Free the occupied slot without discarding the rejected stream's RST. */
    make_header(input, REX_YAMUX_DATA, REX_YAMUX_FLAG_RST, local_id, 0U);
    CHECK(feed_yamux(server, input, sizeof(input), NULL) == REX_OK);
    make_header(input, REX_YAMUX_DATA, REX_YAMUX_FLAG_SYN, 1U, 0U);
    CHECK(feed_yamux(server, input, sizeof(input), NULL) == REX_OK);
    CHECK(rex_yamux_has_stream(server, 1U));
    CHECK(rex_yamux_reset_stream(server, 1U, NULL) == REX_OK);
    CHECK(rex_yamux_open_stream(server, &local_id, NULL) == REX_ERR_AGAIN);
    /* Old transient RST, new ACK, new owned RST. Releasing the first must
       not decrement the new owner's count or recycle its slot early. */
    for (index = 0U; index < 3U; ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        rex_yamux_frame_release(&frame);
        if (index < 2U)
            CHECK(rex_yamux_open_stream(server, &local_id, NULL) == REX_ERR_AGAIN);
    }
    CHECK(rex_yamux_open_stream(server, &local_id, NULL) == REX_OK);
    CHECK(!rex_yamux_failed(server));
    rex_yamux_destroy(server);
}

static void test_reset_and_ping(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u32 stream_id = 0U;
    rex_yamux_event event;

    CHECK(rex_yamux_open_stream(client, &stream_id, NULL) == REX_OK);
    pump(client, server);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    rex_yamux_event_release(&event);
    pump(server, client);

    CHECK(rex_yamux_ping(client, 42U, NULL) == REX_OK);
    pump(client, server);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_PING);
    CHECK(event.ping_value == 42U);
    rex_yamux_event_release(&event);
    pump(server, client);
    CHECK(rex_yamux_next_event(client, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_PING_ACK);
    CHECK(event.ping_value == 42U);
    rex_yamux_event_release(&event);

    CHECK(rex_yamux_reset_stream(client, stream_id, NULL) == REX_OK);
    CHECK(!rex_yamux_has_stream(client, stream_id));
    pump(client, server);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_RESET);
    rex_yamux_event_release(&event);
    CHECK(!rex_yamux_has_stream(server, stream_id));

    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}

static void test_output_byte_stream(void)
{
    static const rex_size sends[] = {3U, 10U, 4U, 19U, 7U};
    static const rex_size charges[] = {43U, 43U, 27U, 12U, 0U};
    static const rex_u8 data[] = "abcdefg";
    rex_yamux_config config;
    rex_yamux *client;
    rex_u8 expected[43];
    rex_u8 out[31];
    rex_u8 again[31];
    rex_u32 id;
    rex_size accepted;
    rex_size copied = 0U;
    rex_size repeated;
    rex_size offset = 0U;
    rex_size index;

    rex_yamux_default_config(&config);
    config.initial_window = 32U;
    config.max_frame_data = 4U;
    config.max_output_bytes = 128U;
    client = make_peer(REX_YAMUX_MODE_CLIENT, &config);
    CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
    rex_yamux_discard_output(client);
    CHECK(rex_yamux_write_stream(client, id, data, 7U, &accepted, NULL) == REX_OK);
    CHECK(accepted == 7U);
    CHECK(rex_yamux_finish_stream(client, id, NULL) == REX_OK);
    make_header(expected, REX_YAMUX_DATA, 0U, id, 4U);
    memcpy(expected + 12U, data, 4U);
    make_header(expected + 16U, REX_YAMUX_DATA, 0U, id, 3U);
    memcpy(expected + 28U, data + 4U, 3U);
    make_header(expected + 31U, REX_YAMUX_DATA, REX_YAMUX_FLAG_FIN, id, 0U);
    CHECK(rex_yamux_consume_output(client, sizeof(expected) + 1U, NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_output_bytes(client) == sizeof(expected));

    for (index = 0U; index < sizeof(sends) / sizeof(sends[0]); ++index) {
        rex_size wanted = sizeof(expected) - offset;

        if (wanted > sizeof(out))
            wanted = sizeof(out);
        CHECK(rex_yamux_copy_output(client, out, sizeof(out), &copied, NULL) == REX_OK);
        CHECK(copied == wanted);
        CHECK(memcmp(out, expected + offset, wanted) == 0);
        CHECK(rex_yamux_copy_output(client, again, sizeof(again), &repeated, NULL) == REX_OK);
        CHECK(repeated == copied && memcmp(out, again, wanted) == 0);
        CHECK(rex_yamux_consume_output(client, sends[index], NULL) == REX_OK);
        offset += sends[index];
        CHECK(rex_yamux_output_bytes(client) == charges[index]);
    }
    CHECK(offset == sizeof(expected));
    CHECK(rex_yamux_copy_output(client, out, sizeof(out), &copied, NULL) == REX_OK);
    CHECK(copied == 0U);
    CHECK(rex_yamux_consume_output(client, 1U, NULL) == REX_ERR_INVALID);
    rex_yamux_destroy(client);
}

static void test_output_capacity_and_owner(void)
{
    rex_yamux_config config;
    rex_yamux *client;
    rex_u8 out[64];
    rex_u32 id;
    rex_u32 next_id;
    rex_size accepted;
    rex_size copied;

    rex_yamux_default_config(&config);
    config.initial_window = 32U;
    config.max_frame_data = 4U;
    config.max_output_bytes = 16U;
    config.max_streams = 1U;
    client = make_peer(REX_YAMUX_MODE_CLIENT, &config);
    CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
    rex_yamux_discard_output(client);
    CHECK(
        rex_yamux_write_stream(client, id, (const rex_u8 *)"data", 4U, &accepted, NULL) == REX_OK
    );
    CHECK(rex_yamux_copy_output(client, out, sizeof(out), &copied, NULL) == REX_OK);
    CHECK(copied == 16U && rex_yamux_output_bytes(client) == 16U);
    CHECK(rex_yamux_write_stream(client, id, out, 1U, &accepted, NULL) == REX_ERR_AGAIN);
    CHECK(accepted == 0U);
    CHECK(rex_yamux_consume_output(client, 15U, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(client) == 16U);
    CHECK(rex_yamux_write_stream(client, id, out, 1U, &accepted, NULL) == REX_ERR_AGAIN);
    CHECK(accepted == 0U);
    CHECK(rex_yamux_consume_output(client, 1U, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(client) == 0U);
    CHECK(rex_yamux_write_stream(client, id, out, 1U, &accepted, NULL) == REX_OK);
    CHECK(accepted == 1U);
    CHECK(rex_yamux_reset_stream(client, id, NULL) == REX_OK);
    CHECK(rex_yamux_open_stream(client, &next_id, NULL) == REX_ERR_AGAIN);
    CHECK(rex_yamux_copy_output(client, out, sizeof(out), &copied, NULL) == REX_OK);
    CHECK(copied == 25U);
    /* DATA storage can leave while the last RST byte still owns the slot. */
    CHECK(rex_yamux_consume_output(client, 24U, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(client) == REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_open_stream(client, &next_id, NULL) == REX_ERR_AGAIN);
    CHECK(rex_yamux_consume_output(client, 1U, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(client) == 0U);
    CHECK(rex_yamux_open_stream(client, &next_id, NULL) == REX_OK);
    rex_yamux_destroy(client);
}

static void owned_buffer(rex_buf *buffer, const char *text, rex_size prefix)
{
    rex_size length = strlen(text);

    rex_buf_init(buffer);
    CHECK(rex_buf_reserve(buffer, prefix + length, NULL) == REX_OK);
    buffer->data += prefix;
    memcpy(buffer->data, text, length);
    buffer->len = length;
}

static void test_owned_output(void)
{
    rex_yamux_config config;
    rex_yamux *client;
    rex_buf buffer;
    rex_buf blocked;
    const rex_u8 *data;
    rex_u8 *payload;
    rex_u8 *allocation;
    rex_u8 expected[REX_YAMUX_HEADER_LEN + 8U];
    rex_size length;
    rex_u32 id;
    unsigned prefix;

    rex_yamux_default_config(&config);
    config.initial_window = 32U;
    config.max_frame_data = 8U;
    config.max_output_bytes = sizeof(expected);
    for (prefix = 0U; prefix <= REX_YAMUX_HEADER_LEN; prefix += REX_YAMUX_HEADER_LEN) {
        client = make_peer(REX_YAMUX_MODE_CLIENT, &config);
        CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
        rex_yamux_discard_output(client);
        CHECK(rex_yamux_stream_write_capacity(client, id) == 8U);
        owned_buffer(&buffer, "abcdefgh", prefix);
        payload = buffer.data;
        CHECK(rex_yamux_write_stream_owned(client, id, &buffer, NULL) == REX_OK);
        CHECK(buffer.base == NULL && buffer.data == NULL && buffer.len == 0U && buffer.cap == 0U);
        CHECK(rex_yamux_send_window(client, id) == 24U);
        CHECK(rex_yamux_stream_write_capacity(client, id) == 0U);
        CHECK(rex_yamux_output_bytes(client) == sizeof(expected));
        owned_buffer(&blocked, "later", 0U);
        allocation = blocked.base;
        CHECK(rex_yamux_write_stream_owned(client, id, &blocked, NULL) == REX_ERR_AGAIN);
        CHECK(blocked.base == allocation && blocked.data == allocation && blocked.len == 5U);

        make_header(expected, REX_YAMUX_DATA, 0U, id, 8U);
        memcpy(expected + REX_YAMUX_HEADER_LEN, "abcdefgh", 8U);
        CHECK(rex_yamux_peek_output(client, &data, &length, NULL) == REX_OK);
        CHECK(length == (prefix != 0U ? sizeof(expected) : REX_YAMUX_HEADER_LEN));
        CHECK(memcmp(data, expected, length) == 0);
        if (prefix != 0U)
            CHECK(data == payload - REX_YAMUX_HEADER_LEN);
        CHECK(rex_yamux_consume_output(client, 3U, NULL) == REX_OK);
        CHECK(rex_yamux_output_bytes(client) == sizeof(expected));
        CHECK(rex_yamux_peek_output(client, &data, &length, NULL) == REX_OK);
        CHECK(length == (prefix != 0U ? sizeof(expected) : REX_YAMUX_HEADER_LEN) - 3U);
        CHECK(memcmp(data, expected + 3U, length) == 0);
        CHECK(rex_yamux_consume_output(client, REX_YAMUX_HEADER_LEN - 3U, NULL) == REX_OK);
        CHECK(rex_yamux_peek_output(client, &data, &length, NULL) == REX_OK);
        CHECK(data == payload && length == 8U && memcmp(data, "abcdefgh", 8U) == 0);
        CHECK(rex_yamux_consume_output(client, 7U, NULL) == REX_OK);
        CHECK(rex_yamux_stream_write_capacity(client, id) == 0U);
        CHECK(rex_yamux_output_bytes(client) == sizeof(expected));
        CHECK(rex_yamux_peek_output(client, &data, &length, NULL) == REX_OK);
        CHECK(data == payload + 7U && length == 1U && *data == 'h');
        CHECK(rex_yamux_consume_output(client, 1U, NULL) == REX_OK);
        CHECK(rex_yamux_output_bytes(client) == 0U);
        CHECK(rex_yamux_stream_write_capacity(client, id) == 8U);
        CHECK(rex_yamux_write_stream_owned(client, id, &blocked, NULL) == REX_OK);
        rex_yamux_discard_output(client);
        CHECK(rex_yamux_peek_output(client, &data, &length, NULL) == REX_OK);
        CHECK(data == NULL && length == 0U);
        rex_buf_free(&buffer);
        rex_buf_free(&blocked);
        rex_yamux_destroy(client);
    }
}

static void test_owned_frame_lifetime(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_yamux_frame frame;
    rex_buf buffer;
    rex_u8 *allocation;
    rex_u8 *payload;
    rex_u32 id;

    CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
    rex_yamux_discard_output(client);
    owned_buffer(&buffer, "retained", REX_YAMUX_HEADER_LEN);
    allocation = buffer.base;
    payload = buffer.data;
    CHECK(rex_yamux_write_stream_owned(client, id + 2U, &buffer, NULL) == REX_ERR_INVALID);
    CHECK(buffer.base == allocation && buffer.data == payload && buffer.len == 8U);
    CHECK(rex_yamux_write_stream_owned(client, id, &buffer, NULL) == REX_OK);
    CHECK(rex_yamux_next_frame(client, &frame));
    CHECK(frame.allocation == allocation && frame.body == payload && frame.body_len == 8U);
    CHECK(rex_yamux_output_bytes(client) == 0U);
    rex_yamux_destroy(client);
    CHECK(memcmp(frame.body, "retained", 8U) == 0);
    rex_yamux_frame_release(&frame);
    CHECK(frame.allocation == NULL && frame.body == NULL && frame.body_len == 0U);
    rex_yamux_frame_release(&frame);
}

static void test_owned_multiframe(void)
{
    rex_yamux_config config;
    rex_yamux *client;
    rex_buf buffer;
    rex_buf wire;
    rex_u8 expected[2U * REX_YAMUX_HEADER_LEN + 7U];
    rex_u32 id;

    rex_yamux_default_config(&config);
    config.max_frame_data = 4U;
    client = make_peer(REX_YAMUX_MODE_CLIENT, &config);
    CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
    rex_yamux_discard_output(client);
    owned_buffer(&buffer, "abcdefg", 3U);
    CHECK(rex_yamux_write_stream_owned(client, id, &buffer, NULL) == REX_OK);
    CHECK(buffer.base == NULL && buffer.len == 0U);
    make_header(expected, REX_YAMUX_DATA, 0U, id, 4U);
    memcpy(expected + REX_YAMUX_HEADER_LEN, "abcd", 4U);
    make_header(expected + REX_YAMUX_HEADER_LEN + 4U, REX_YAMUX_DATA, 0U, id, 3U);
    memcpy(expected + 2U * REX_YAMUX_HEADER_LEN + 4U, "efg", 3U);
    rex_buf_init(&wire);
    CHECK(rex_yamux_take_output(client, &wire, NULL) == REX_OK);
    CHECK(wire.len == sizeof(expected) && memcmp(wire.data, expected, sizeof(expected)) == 0);
    rex_buf_free(&wire);
    rex_yamux_destroy(client);
}

static void test_peek_credit_snapshot(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u8 input[REX_YAMUX_HEADER_LEN + 2U];
    rex_u8 expected[REX_YAMUX_HEADER_LEN];
    const rex_u8 *data;
    rex_size length;
    rex_u32 id;

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(input, REX_YAMUX_DATA, 0U, id, 2U);
    memcpy(input + REX_YAMUX_HEADER_LEN, "ab", 2U);
    CHECK(feed_yamux(server, input, sizeof(input), NULL) == REX_OK);
    CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
    CHECK(rex_yamux_stream_write_capacity(server, id) == 0U);
    CHECK(rex_yamux_peek_output(server, &data, &length, NULL) == REX_OK);
    make_header(expected, REX_YAMUX_WINDOW_UPDATE, 0U, id, 1U);
    CHECK(length == sizeof(expected) && memcmp(data, expected, sizeof(expected)) == 0);
    CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
    CHECK(rex_yamux_stream_write_capacity(server, id) == 0U);
    CHECK(rex_yamux_peek_output(server, &data, &length, NULL) == REX_OK);
    CHECK(length == sizeof(expected) && memcmp(data, expected, sizeof(expected)) == 0);
    CHECK(rex_yamux_consume_output(server, 5U, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 2U * REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_peek_output(server, &data, &length, NULL) == REX_OK);
    CHECK(length == sizeof(expected) - 5U && memcmp(data, expected + 5U, length) == 0);
    CHECK(rex_yamux_consume_output(server, sizeof(expected) - 5U, NULL) == REX_OK);
    CHECK(rex_yamux_peek_output(server, &data, &length, NULL) == REX_OK);
    CHECK(length == sizeof(expected) && memcmp(data, expected, sizeof(expected)) == 0);
    CHECK(rex_yamux_consume_output(server, length, NULL) == REX_OK);
    CHECK(rex_yamux_output_bytes(server) == 0U);
    CHECK(rex_yamux_stream_write_capacity(server, id) == 2U);
    rex_yamux_destroy(server);
}

#if defined(REX_YAMUX_TEST)
static void test_owned_frame_allocation_failure(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_buf buffer;
    rex_u8 *allocation;
    rex_u32 id;
    unsigned index;

    CHECK(rex_yamux_open_stream(client, &id, NULL) == REX_OK);
    rex_yamux_discard_output(client);
    for (index = 0U; index < 8U; ++index)
        CHECK(rex_yamux_ping(client, index, NULL) == REX_OK);
    owned_buffer(&buffer, "retained", REX_YAMUX_HEADER_LEN);
    allocation = buffer.base;
    rex_yamux_test_fail_frames(1);
    CHECK(rex_yamux_write_stream_owned(client, id, &buffer, NULL) == REX_ERR_NOMEM);
    rex_yamux_test_fail_frames(0);
    CHECK(buffer.base == allocation && buffer.data == allocation + REX_YAMUX_HEADER_LEN);
    CHECK(buffer.len == 8U && memcmp(buffer.data, "retained", 8U) == 0);
    CHECK(rex_yamux_output_bytes(client) == 8U * REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_send_window(client, id) == REX_YAMUX_INITIAL_WINDOW);
    CHECK(rex_yamux_write_stream_owned(client, id, &buffer, NULL) == REX_OK);
    rex_yamux_destroy(client);
    rex_buf_free(&buffer);
}
#endif

static void test_output_credit_snapshot(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u8 input[REX_YAMUX_HEADER_LEN + 2U];
    rex_u8 expected[2U * REX_YAMUX_HEADER_LEN];
    rex_u8 out[sizeof(expected)];
    rex_u32 id;
    rex_u32 next_id;
    rex_size copied = 0U;
    unsigned closing;

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    config.max_streams = 1U;
    for (closing = 0U; closing < 2U; ++closing) {
        server = make_peer(REX_YAMUX_MODE_SERVER, &config);
        CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
        rex_yamux_discard_output(server);
        make_header(input, REX_YAMUX_DATA, 0U, id, 2U);
        input[REX_YAMUX_HEADER_LEN] = 'a';
        input[REX_YAMUX_HEADER_LEN + 1U] = 'b';
        CHECK(feed_yamux(server, input, sizeof(input), NULL) == REX_OK);
        CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
        make_header(expected, REX_YAMUX_WINDOW_UPDATE, 0U, id, 1U);
        CHECK(rex_yamux_copy_output(server, out, sizeof(out), &copied, NULL) == REX_OK);
        CHECK(copied == REX_YAMUX_HEADER_LEN);
        CHECK(memcmp(out, expected, REX_YAMUX_HEADER_LEN) == 0);
        /* New credit cannot change an already staged header. */
        CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
        CHECK(rex_yamux_copy_output(server, out, sizeof(out), &copied, NULL) == REX_OK);
        CHECK(copied == REX_YAMUX_HEADER_LEN);
        CHECK(memcmp(out, expected, REX_YAMUX_HEADER_LEN) == 0);
        if (closing) {
            /* Removal drops only credit not yet committed to a wire header. */
            CHECK(rex_yamux_reset_stream(server, id, NULL) == REX_OK);
            make_header(
                expected + REX_YAMUX_HEADER_LEN,
                REX_YAMUX_DATA,
                REX_YAMUX_FLAG_RST,
                id,
                0U
            );
            CHECK(rex_yamux_copy_output(server, out, sizeof(out), &copied, NULL) == REX_OK);
            CHECK(copied == sizeof(expected) && memcmp(out, expected, sizeof(expected)) == 0);
            CHECK(rex_yamux_consume_output(server, 5U, NULL) == REX_OK);
            CHECK(rex_yamux_open_stream(server, &next_id, NULL) == REX_ERR_AGAIN);
            CHECK(rex_yamux_copy_output(server, out, sizeof(out), &copied, NULL) == REX_OK);
            CHECK(copied == sizeof(expected) - 5U);
            CHECK(memcmp(out, expected + 5U, sizeof(expected) - 5U) == 0);
            CHECK(rex_yamux_consume_output(server, copied, NULL) == REX_OK);
            CHECK(rex_yamux_output_bytes(server) == 0U);
            CHECK(rex_yamux_open_stream(server, &next_id, NULL) == REX_OK);
        } else {
            CHECK(rex_yamux_consume_output(server, REX_YAMUX_HEADER_LEN, NULL) == REX_OK);
            CHECK(rex_yamux_output_bytes(server) == REX_YAMUX_HEADER_LEN);
            CHECK(rex_yamux_copy_output(server, out, sizeof(out), &copied, NULL) == REX_OK);
            CHECK(copied == REX_YAMUX_HEADER_LEN);
            CHECK(memcmp(out, expected, REX_YAMUX_HEADER_LEN) == 0);
            CHECK(rex_yamux_consume_output(server, REX_YAMUX_HEADER_LEN, NULL) == REX_OK);
            CHECK(rex_yamux_output_bytes(server) == 0U);
        }
        rex_yamux_destroy(server);
    }
}

static void drain_output_expected(
    rex_yamux *server,
    const rex_u8 *expected,
    rex_size expected_len,
    rex_size *offset
)
{
    rex_u8 out[37];
    rex_size copied;

    while (*offset < expected_len) {
        rex_size sent;

        CHECK(rex_yamux_copy_output(server, out, sizeof(out), &copied, NULL) == REX_OK);
        if (copied == 0U)
            break;
        CHECK(copied <= expected_len - *offset);
        if (copied > expected_len - *offset)
            break;
        CHECK(memcmp(out, expected + *offset, copied) == 0);
        sent = copied < 7U ? copied : 7U;
        CHECK(rex_yamux_consume_output(server, sent, NULL) == REX_OK);
        *offset += sent;
    }
}

static void test_output_control_progress(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u8 input[40U * REX_YAMUX_HEADER_LEN];
    rex_u8 expected[41U * REX_YAMUX_HEADER_LEN];
    rex_yamux_event event;
    rex_u32 id;
    rex_size offset = 0U;
    unsigned index;

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(input, REX_YAMUX_DATA, 0U, id, 1U);
    input[REX_YAMUX_HEADER_LEN] = 'x';
    CHECK(feed_yamux(server, input, REX_YAMUX_HEADER_LEN + 1U, NULL) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event));
    CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
    rex_yamux_event_release(&event);
    for (index = 0U; index < 40U; ++index) {
        rex_size position = index < 16U ? index : index + 1U;

        make_header(
            input + index * REX_YAMUX_HEADER_LEN,
            REX_YAMUX_PING,
            REX_YAMUX_FLAG_SYN,
            0U,
            index
        );
        make_header(
            expected + position * REX_YAMUX_HEADER_LEN,
            REX_YAMUX_PING,
            REX_YAMUX_FLAG_ACK,
            0U,
            index
        );
    }
    make_header(expected + 16U * REX_YAMUX_HEADER_LEN, REX_YAMUX_WINDOW_UPDATE, 0U, id, 1U);
    for (index = 0U; index < 16U; ++index)
        CHECK(
            feed_yamux(server, input + index * REX_YAMUX_HEADER_LEN, REX_YAMUX_HEADER_LEN, NULL)
            == REX_OK
        );
    CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
    index = 16U;
    while (index < 40U) {
        rex_result result =
            feed_yamux(server, input + index * REX_YAMUX_HEADER_LEN, REX_YAMUX_HEADER_LEN, NULL);

        if (result == REX_OK) {
            ++index;
            continue;
        }
        CHECK(result == REX_ERR_AGAIN);
        drain_output_expected(server, expected, sizeof(expected), &offset);
    }
    drain_output_expected(server, expected, sizeof(expected), &offset);
    CHECK(offset == sizeof(expected));
    CHECK(rex_yamux_output_bytes(server) == 0U);
    CHECK(!rex_yamux_input_blocked(server));
    CHECK(!rex_yamux_failed(server));
    for (index = 0U; index < 40U; ++index) {
        CHECK(rex_yamux_next_event(server, &event));
        CHECK(event.type == REX_YAMUX_EV_PING && event.ping_value == index);
        rex_yamux_event_release(&event);
    }
    CHECK(!rex_yamux_next_event(server, &event));
    rex_yamux_destroy(server);
}

static void test_go_away_and_failure(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_u8 frame[REX_YAMUX_HEADER_LEN];
    rex_yamux_event event;

    make_header(frame, REX_YAMUX_GO_AWAY, 0U, 0U, 0U);
    CHECK(feed_yamux(client, frame, sizeof(frame), NULL) == REX_OK);
    CHECK(rex_yamux_closed(client));
    CHECK(rex_yamux_next_event(client, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_CONNECTION_CLOSED);
    rex_yamux_event_release(&event);
    rex_yamux_destroy(client);

    client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_SYN, 0U, 0U);
    CHECK(feed_yamux(client, frame, sizeof(frame), NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(client));
    CHECK(rex_yamux_next_event(client, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_ERROR);
    rex_yamux_event_release(&event);
    rex_yamux_destroy(client);
}

static void test_server_initiated_stream(void)
{
    rex_yamux *client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u32 stream_id = 0U;
    rex_yamux_event event;

    CHECK(rex_yamux_open_stream(server, &stream_id, NULL) == REX_OK);
    CHECK(stream_id == 2U);
    pump(server, client);
    CHECK(rex_yamux_next_event(client, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_OPENED);
    CHECK(event.stream_id == stream_id);
    rex_yamux_event_release(&event);
    pump(client, server);

    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}

static void test_invalid_header_streaming(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_yamux_event event;
    rex_u8 frame[REX_YAMUX_HEADER_LEN];
    rex_error err;

    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    make_header(frame, REX_YAMUX_DATA, 0U, 1U, 0U);
    frame[0] = 1U;
    rex_error_clear(&err);
    CHECK(feed_yamux(server, frame, sizeof(frame), &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_ERROR);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_next_event(server, &event) == 0);
    rex_yamux_destroy(server);

    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    make_header(frame, REX_YAMUX_DATA, 0U, 1U, 0U);
    frame[1] = 4U;
    rex_error_clear(&err);
    CHECK(feed_yamux(server, frame, sizeof(frame), &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);

    rex_yamux_default_config(&config);
    config.max_frame_data = 32U;
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    make_header(frame, REX_YAMUX_DATA, 0U, 1U, 33U);
    rex_error_clear(&err);
    CHECK(feed_yamux(server, frame, sizeof(frame), &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);
}

static void test_receive_window_exceeded(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u32 id = 0U;
    rex_u8 input[REX_YAMUX_HEADER_LEN + 3U];

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(input, REX_YAMUX_DATA, 0U, id, 3U);
    input[REX_YAMUX_HEADER_LEN] = 'a';
    input[REX_YAMUX_HEADER_LEN + 1U] = 'b';
    input[REX_YAMUX_HEADER_LEN + 2U] = 'c';
    CHECK(feed_yamux(server, input, sizeof(input), NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);
}

static void test_window_update_overflow(void)
{
    rex_yamux_config config;
    rex_yamux *server;
    rex_u32 id = 0U;
    rex_u8 frame[REX_YAMUX_HEADER_LEN];

    rex_yamux_default_config(&config);
    config.initial_window = 0xFFFFFFFFU;
    server = make_peer(REX_YAMUX_MODE_SERVER, &config);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(frame, REX_YAMUX_WINDOW_UPDATE, 0U, id, 1U);
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);
}

static void test_frame_flag_combinations(void)
{
    rex_yamux *server;
    rex_yamux_event event;
    rex_u8 frame[REX_YAMUX_HEADER_LEN + 1U];
    rex_u32 id = 0U;

    /* DATA after FIN with payload is a protocol error. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_FIN, id, 0U);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_CLOSED);
    rex_yamux_event_release(&event);
    make_header(frame, REX_YAMUX_DATA, 0U, id, 1U);
    frame[REX_YAMUX_HEADER_LEN] = 'x';
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);

    /* Duplicate SYN. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_SYN, 1U, 0U);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_OK);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);

    /* Wrong parity for a server. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_SYN, 2U, 0U);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);

    /* Zero stream id. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_SYN, 0U, 0U);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);

    /* DATA|FIN with payload produces DATA then CLOSED. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_FIN, id, 1U);
    frame[REX_YAMUX_HEADER_LEN] = 'x';
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
    CHECK(event.len == 1U);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_CLOSED);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_has_stream(server, id));
    rex_yamux_destroy(server);

    /* DATA|RST with payload retires the stream and frees the payload. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_RST, id, 1U);
    frame[REX_YAMUX_HEADER_LEN] = 'x';
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_RESET);
    rex_yamux_event_release(&event);
    CHECK(!rex_yamux_has_stream(server, id));
    rex_yamux_destroy(server);

    /* WINDOW_UPDATE|FIN and WINDOW_UPDATE|RST. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(frame, REX_YAMUX_WINDOW_UPDATE, REX_YAMUX_FLAG_FIN, id, 0U);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_CLOSED);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_has_stream(server, id));
    make_header(frame, REX_YAMUX_WINDOW_UPDATE, REX_YAMUX_FLAG_RST, id, 0U);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_RESET);
    rex_yamux_event_release(&event);
    CHECK(!rex_yamux_has_stream(server, id));
    rex_yamux_destroy(server);

    /* PING without SYN or ACK. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    make_header(frame, REX_YAMUX_PING, 0U, 0U, 0U);
    CHECK(feed_yamux(server, frame, REX_YAMUX_HEADER_LEN, NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_destroy(server);
}

static void test_input_api_errors(void)
{
    rex_yamux *server;
    rex_u8 *dst = NULL;
    rex_size capacity = 0U;
    rex_u8 frame[REX_YAMUX_HEADER_LEN];
    rex_u8 input[REX_YAMUX_HEADER_LEN + 2U];
    rex_yamux_event event;
    rex_error err;
    rex_u32 id = 0U;

    rex_error_clear(&err);
    CHECK(rex_yamux_input_reserve(NULL, &dst, &capacity, &err) == REX_ERR_INVALID);
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    CHECK(rex_yamux_input_reserve(server, NULL, &capacity, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_input_reserve(server, &dst, NULL, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_input_commit(NULL, 1U, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_input_commit(server, 0U, &err) == REX_OK);

    /* Commit beyond the reserved header. */
    CHECK(rex_yamux_input_reserve(server, &dst, &capacity, &err) == REX_OK);
    CHECK(capacity == REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_input_commit(server, capacity + 1U, &err) == REX_ERR_INVALID);

    /* Split header. */
    make_header(frame, REX_YAMUX_PING, REX_YAMUX_FLAG_SYN, 0U, 7U);
    CHECK(rex_yamux_input_reserve(server, &dst, &capacity, &err) == REX_OK);
    memcpy(dst, frame, 6U);
    CHECK(rex_yamux_input_commit(server, 6U, &err) == REX_OK);
    CHECK(rex_yamux_input_reserve(server, &dst, &capacity, &err) == REX_OK);
    CHECK(capacity == 6U);
    memcpy(dst, frame + 6U, 6U);
    CHECK(rex_yamux_input_commit(server, 6U, &err) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_PING);
    rex_yamux_event_release(&event);
    rex_yamux_destroy(server);

    /* Commit beyond the reserved payload. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
    rex_yamux_discard_output(server);
    make_header(input, REX_YAMUX_DATA, 0U, id, 2U);
    input[REX_YAMUX_HEADER_LEN] = 'a';
    input[REX_YAMUX_HEADER_LEN + 1U] = 'b';
    CHECK(rex_yamux_input_reserve(server, &dst, &capacity, &err) == REX_OK);
    memcpy(dst, input, REX_YAMUX_HEADER_LEN);
    CHECK(rex_yamux_input_commit(server, REX_YAMUX_HEADER_LEN, &err) == REX_OK);
    CHECK(rex_yamux_input_reserve(server, &dst, &capacity, &err) == REX_OK);
    CHECK(capacity == 2U);
    CHECK(rex_yamux_input_commit(server, 3U, &err) == REX_ERR_INVALID);
    memcpy(dst, input + REX_YAMUX_HEADER_LEN, 2U);
    CHECK(rex_yamux_input_commit(server, 2U, &err) == REX_OK);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
    CHECK(event.len == 2U);
    rex_yamux_event_release(&event);
    rex_yamux_destroy(server);

    /* Failed connections reject both APIs. */
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    make_header(frame, REX_YAMUX_DATA, 0U, 0U, 0U);
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    CHECK(rex_yamux_input_reserve(server, &dst, &capacity, &err) == REX_ERR_CLOSED);
    CHECK(rex_yamux_input_commit(server, 1U, &err) == REX_ERR_CLOSED);
    rex_yamux_destroy(server);
}

static void test_output_frame_compaction(void)
{
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u8 input[13U * REX_YAMUX_HEADER_LEN];
    rex_yamux_frame frame;
    rex_yamux_header header;
    unsigned index;

    for (index = 0U; index < 13U; ++index)
        make_header(
            input + index * REX_YAMUX_HEADER_LEN,
            REX_YAMUX_PING,
            REX_YAMUX_FLAG_SYN,
            0U,
            index
        );
    for (index = 0U; index < 8U; ++index)
        CHECK(
            feed_yamux(server, input + index * REX_YAMUX_HEADER_LEN, REX_YAMUX_HEADER_LEN, NULL)
            == REX_OK
        );
    for (index = 0U; index < 4U; ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), 16384U, &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_PING && header.length == index);
        rex_yamux_frame_release(&frame);
    }
    for (index = 8U; index < 13U; ++index)
        CHECK(
            feed_yamux(server, input + index * REX_YAMUX_HEADER_LEN, REX_YAMUX_HEADER_LEN, NULL)
            == REX_OK
        );
    for (index = 4U; index < 13U; ++index) {
        CHECK(rex_yamux_next_frame(server, &frame));
        CHECK(
            rex_yamux_decode_header(frame.header, sizeof(frame.header), 16384U, &header)
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type == REX_YAMUX_PING && header.length == index);
        rex_yamux_frame_release(&frame);
    }
    CHECK(!rex_yamux_next_frame(server, &frame));
    rex_yamux_destroy(server);
}

static void test_output_api_errors(void)
{
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_yamux_frame frame;
    rex_buf out;
    rex_size copied = 1U;
    rex_size length = 1U;
    const rex_u8 *data = NULL;
    rex_error err;
    rex_u8 buffer[REX_YAMUX_HEADER_LEN];
    rex_u8 input[REX_YAMUX_HEADER_LEN];

    rex_error_clear(&err);
    CHECK(rex_yamux_copy_output(NULL, buffer, sizeof(buffer), &copied, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_copy_output(server, NULL, sizeof(buffer), &copied, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_copy_output(server, buffer, 0U, &copied, &err) == REX_OK);
    CHECK(copied == 0U);
    CHECK(rex_yamux_peek_output(NULL, &data, &length, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_peek_output(server, NULL, &length, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_peek_output(server, &data, NULL, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_peek_output(server, &data, &length, &err) == REX_OK);
    CHECK(data == NULL && length == 0U);
    CHECK(rex_yamux_stream_write_capacity(NULL, 1U) == 0U);
    CHECK(rex_yamux_consume_output(NULL, 0U, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_consume_output(server, 1U, &err) == REX_ERR_INVALID);
    CHECK(rex_yamux_next_frame(NULL, &frame) == 0);
    CHECK(rex_yamux_next_frame(server, NULL) == 0);
    CHECK(rex_yamux_closed(NULL));
    CHECK(rex_yamux_failed(NULL));
    CHECK(strcmp(rex_yamux_last_error(NULL), "") == 0);
    CHECK(!rex_yamux_input_blocked(NULL));
    CHECK(!rex_yamux_has_stream(NULL, 1U));
    CHECK(rex_yamux_stream_count(NULL) == 0U);
    CHECK(rex_yamux_send_window(NULL, 1U) == 0U);
    CHECK(rex_yamux_recv_window(NULL, 1U) == 0U);
    CHECK(rex_yamux_output_bytes(NULL) == 0U);
    rex_yamux_frame_release(NULL);
    rex_yamux_discard_output(NULL);
#if defined(REX_YAMUX_TEST)
    CHECK(rex_yamux_test_event_count(NULL) == 0U);
#endif
    rex_buf_init(&out);
    CHECK(rex_yamux_take_output(NULL, &out, &err) == REX_ERR_INVALID);
    rex_buf_free(&out);

    make_header(input, REX_YAMUX_PING, REX_YAMUX_FLAG_SYN, 0U, 7U);
    CHECK(feed_yamux(server, input, sizeof(input), NULL) == REX_OK);
    CHECK(rex_yamux_copy_output(server, buffer, 4U, &copied, &err) == REX_OK);
    CHECK(copied == 4U);
    CHECK(rex_yamux_consume_output(server, 4U, &err) == REX_OK);
    CHECK(!rex_yamux_next_frame(server, &frame));
    rex_buf_init(&out);
    CHECK(rex_yamux_take_output(server, &out, &err) == REX_ERR_INVALID);
    rex_buf_free(&out);
    rex_yamux_destroy(server);
}

#if defined(REX_YAMUX_TEST)
static void test_receive_accounting_overflow(void)
{
    rex_yamux_config config;
    unsigned pending;

    rex_yamux_default_config(&config);
    config.initial_window = 2U;
    for (pending = 0U; pending < 2U; ++pending) {
        rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, &config);
        rex_u32 id = 0U;
        rex_yamux_event event;
        rex_error error;
        rex_u8 ping[REX_YAMUX_HEADER_LEN];
        const char *message =
            pending ? "pending window update overflow" : "receive window overflow";

        CHECK(rex_yamux_open_stream(server, &id, NULL) == REX_OK);
        rex_yamux_discard_output(server);
        if (pending) {
            CHECK(rex_yamux_test_set_receive_state(server, id, 0U, 0U, 1U) == REX_OK);
            CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
            CHECK(rex_yamux_test_set_pending_delta(server, id, 0xFFFFFFFEU) == REX_OK);
        }
        /* The last representable value succeeds before the next increment fails. */
        CHECK(
            rex_yamux_test_set_receive_state(server, id, pending ? 0U : 0xFFFFFFFEU, 0U, 1U)
            == REX_OK
        );
        CHECK(rex_yamux_consume_stream(server, id, 1U, NULL) == REX_OK);
        CHECK(!rex_yamux_failed(server));
        CHECK(
            rex_yamux_test_set_receive_state(server, id, pending ? 0U : 0xFFFFFFFFU, 0U, 1U)
            == REX_OK
        );
        make_header(ping, REX_YAMUX_PING, REX_YAMUX_FLAG_ACK, 0U, 9U);
        CHECK(feed_yamux(server, ping, sizeof(ping), NULL) == REX_OK);
        CHECK(rex_yamux_output_bytes(server) > 0U);
        rex_error_clear(&error);
        CHECK(rex_yamux_consume_stream(server, id, 1U, &error) == REX_ERR_INVALID);
        CHECK(error.code == REX_ERR_INVALID && strcmp(error.message, message) == 0);
        CHECK(rex_yamux_failed(server) && rex_yamux_closed(server));
        CHECK(strcmp(rex_yamux_last_error(server), message) == 0);
        CHECK(rex_yamux_output_bytes(server) == 0U);
        CHECK(rex_yamux_next_event(server, &event));
        CHECK(event.type == REX_YAMUX_EV_PING_ACK && event.ping_value == 9U);
        rex_yamux_event_release(&event);
        CHECK(rex_yamux_next_event(server, &event));
        CHECK(event.type == REX_YAMUX_EV_ERROR);
        rex_yamux_event_release(&event);
        CHECK(!rex_yamux_next_event(server, &event));
        CHECK(rex_yamux_consume_stream(server, id, 1U, &error) == REX_ERR_CLOSED);
        CHECK(!rex_yamux_next_event(server, &event));
        rex_yamux_destroy(server);
    }
}

static void test_terminal_error_synthesis(void)
{
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u8 frame[REX_YAMUX_HEADER_LEN];
    rex_yamux_event event;

    rex_yamux_test_fail_events(1);
    make_header(frame, REX_YAMUX_DATA, 0U, 1U, 0U);
    frame[0] = 1U;
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_ERR_INVALID);
    CHECK(rex_yamux_failed(server));
    rex_yamux_test_fail_events(0);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_ERROR);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_next_event(server, &event) == 0);
    rex_yamux_destroy(server);
}
#endif

#if defined(REX_YAMUX_TEST)
static void test_event_compaction(void)
{
    rex_yamux *server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_u8 frame[REX_YAMUX_HEADER_LEN];
    rex_yamux_event event;
    rex_u32 value;

    for (value = 0U; value < 8U; ++value) {
        make_header(frame, REX_YAMUX_PING, REX_YAMUX_FLAG_SYN, 0U, value);
        CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_OK);
    }
    CHECK(rex_yamux_test_event_count(server) == 8U);
    for (value = 0U; value < 2U; ++value) {
        CHECK(rex_yamux_next_event(server, &event) == 1);
        CHECK(event.type == REX_YAMUX_EV_PING);
        CHECK(event.ping_value == value);
        rex_yamux_event_release(&event);
    }
    make_header(frame, REX_YAMUX_PING, REX_YAMUX_FLAG_SYN, 0U, 8U);
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_OK);
    CHECK(rex_yamux_test_event_count(server) == 7U);
    for (value = 2U; value <= 8U; ++value) {
        CHECK(rex_yamux_next_event(server, &event) == 1);
        CHECK(event.type == REX_YAMUX_EV_PING);
        CHECK(event.ping_value == value);
        rex_yamux_event_release(&event);
    }
    CHECK(rex_yamux_next_event(server, &event) == 0);
    rex_yamux_destroy(server);
}
#endif

#if defined(REX_YAMUX_TEST)
static void test_event_failures(void)
{
    rex_yamux *client;
    rex_yamux *server;
    rex_u8 frame[REX_YAMUX_HEADER_LEN];
    rex_yamux_event event;
    rex_u32 stream_id = 0U;
    rex_buf syn;
    rex_buf ack;
    rex_buf data;
    rex_size accepted = 0U;

    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    rex_yamux_test_fail_events(1);
    make_header(frame, REX_YAMUX_DATA, REX_YAMUX_FLAG_SYN, 1U, 0U);
    CHECK(feed_yamux(server, frame, sizeof(frame), NULL) == REX_OK);
    CHECK(!rex_yamux_failed(server));
    CHECK(rex_yamux_test_event_count(server) == 0U);
    CHECK(rex_yamux_next_event(server, &event) == 0);
    rex_yamux_test_fail_events(0);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_OPENED);
    rex_yamux_event_release(&event);
    rex_yamux_destroy(server);

    client = make_peer(REX_YAMUX_MODE_CLIENT, NULL);
    server = make_peer(REX_YAMUX_MODE_SERVER, NULL);
    CHECK(rex_yamux_open_stream(client, &stream_id, NULL) == REX_OK);
    rex_buf_init(&syn);
    CHECK(rex_yamux_take_output(client, &syn, NULL) == REX_OK);
    CHECK(feed_yamux(server, syn.data, syn.len, NULL) == REX_OK);
    rex_buf_free(&syn);
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_OPENED);
    rex_yamux_event_release(&event);
    rex_buf_init(&ack);
    CHECK(rex_yamux_take_output(server, &ack, NULL) == REX_OK);
    CHECK(feed_yamux(client, ack.data, ack.len, NULL) == REX_OK);
    rex_buf_free(&ack);

    CHECK(
        rex_yamux_write_stream(client, stream_id, (const rex_u8 *)"x", 1U, &accepted, NULL)
        == REX_OK
    );
    rex_buf_init(&data);
    CHECK(rex_yamux_take_output(client, &data, NULL) == REX_OK);
    rex_yamux_test_fail_data(1);
    CHECK(feed_yamux(server, data.data, data.len, NULL) == REX_ERR_AGAIN);
    CHECK(!rex_yamux_failed(server));
    rex_yamux_test_fail_data(0);
    CHECK(
        feed_yamux(server, data.data + REX_YAMUX_HEADER_LEN, data.len - REX_YAMUX_HEADER_LEN, NULL)
        == REX_OK
    );
    CHECK(rex_yamux_next_event(server, &event) == 1);
    CHECK(event.type == REX_YAMUX_EV_STREAM_DATA);
    CHECK(event.len == 1U);
    rex_yamux_event_release(&event);
    CHECK(rex_yamux_next_event(server, &event) == 0);
    rex_buf_free(&data);
    rex_yamux_destroy(client);
    rex_yamux_destroy(server);
}
#endif

int main(void)
{
    test_header();
    test_establish_stream();
    test_data_and_fin();
    test_window_update();
    test_reset_and_ping();
    test_late_data_after_close();
    test_go_away_and_failure();
    test_server_initiated_stream();
    test_pending_accounting();
    test_control_backpressure();
    test_control_input_saturation();
    test_credit_before_more_control_input();
    test_rejected_id_control_ownership();
    test_output_byte_stream();
    test_output_capacity_and_owner();
    test_owned_output();
    test_owned_frame_lifetime();
    test_owned_multiframe();
    test_peek_credit_snapshot();
    test_output_credit_snapshot();
    test_output_control_progress();
    test_invalid_header_streaming();
    test_receive_window_exceeded();
    test_window_update_overflow();
    test_frame_flag_combinations();
    test_input_api_errors();
    test_output_frame_compaction();
    test_output_api_errors();
#if defined(REX_YAMUX_TEST)
    test_owned_frame_allocation_failure();
    test_frame_allocation_failure();
    test_pending_allocation_failure();
    test_pending_queue_compaction();
    test_receive_accounting_overflow();
    test_terminal_error_synthesis();
    test_event_compaction();
    test_event_failures();
#endif
    if (failures != 0) {
        fprintf(stderr, "%d yamux test failure(s)\n", failures);
        return 1;
    }
    printf("yamux tests passed\n");
    return 0;
}

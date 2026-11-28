#include "rex/rex_yamux.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    rex_u32 id;
    rex_u32 send_window;
    rex_u32 recv_window;
    rex_u32 pending_update;
    rex_u32 unconsumed;
    rex_u8 acked;
    rex_u8 fin_sent;
    rex_u8 fin_received;
    rex_u8 in_use;
} rex_yamux_stream_state;

typedef struct {
    rex_u32 id;
    rex_u32 delta;
} rex_yamux_pending_update;

struct rex_yamux {
    rex_yamux_mode mode;
    rex_yamux_config config;
    rex_bool closed;
    rex_bool failed;
    char last_error[160];
    rex_u32 next_stream_id;
    rex_yamux_stream_state *streams;
    rex_u32 stream_capacity;
    rex_u32 stream_used;
    rex_buf input;
    rex_yamux_event *events;
    rex_size event_head;
    rex_size event_count;
    rex_size event_cap;
    rex_yamux_frame *frames;
    rex_size frame_head;
    rex_size frame_count;
    rex_size frame_cap;
    rex_size queued_output_bytes;
    rex_yamux_pending_update *pending;
    rex_size pending_head;
    rex_size pending_count;
    rex_size pending_cap;
};

#if defined(REX_YAMUX_TEST)
static int yamux_test_fail_events;
static int yamux_test_fail_data;

void rex_yamux_test_fail_events(int enabled)
{
    yamux_test_fail_events = enabled;
}

void rex_yamux_test_fail_data(int enabled)
{
    yamux_test_fail_data = enabled;
}

rex_size rex_yamux_test_event_count(const rex_yamux *connection)
{
    return connection != NULL ? connection->event_count : 0U;
}
#endif

static rex_u16 read_be16(const rex_u8 *data)
{
    return (rex_u16)(((rex_u16)data[0] << 8) | (rex_u16)data[1]);
}

static rex_u32 read_be32(const rex_u8 *data)
{
    return ((rex_u32)data[0] << 24) | ((rex_u32)data[1] << 16) | ((rex_u32)data[2] << 8)
           | (rex_u32)data[3];
}

static void write_be16(rex_u8 *data, rex_u16 value)
{
    data[0] = (rex_u8)(value >> 8);
    data[1] = (rex_u8)value;
}

static void write_be32(rex_u8 *data, rex_u32 value)
{
    data[0] = (rex_u8)(value >> 24);
    data[1] = (rex_u8)(value >> 16);
    data[2] = (rex_u8)(value >> 8);
    data[3] = (rex_u8)value;
}

void rex_yamux_default_config(rex_yamux_config *config)
{
    if (config == NULL)
        return;
    config->initial_window = REX_YAMUX_INITIAL_WINDOW;
    config->max_frame_data = REX_YAMUX_MAX_FRAME_DATA;
    config->max_streams = REX_YAMUX_DEFAULT_MAX_STREAMS;
    config->max_output_bytes = REX_YAMUX_DEFAULT_MAX_OUTPUT;
}

rex_yamux_header_result rex_yamux_decode_header(
    const rex_u8 *data,
    rex_size len,
    rex_u32 max_frame_data,
    rex_yamux_header *out
)
{
    rex_u32 length;

    if (data == NULL || out == NULL || len < REX_YAMUX_HEADER_LEN)
        return REX_YAMUX_HEADER_TRUNCATED;
    if (data[0] != REX_YAMUX_VERSION)
        return REX_YAMUX_HEADER_BAD_VERSION;
    if (data[1] > (rex_u8)REX_YAMUX_GO_AWAY)
        return REX_YAMUX_HEADER_BAD_TYPE;
    length = read_be32(data + 8U);
    if (data[1] == (rex_u8)REX_YAMUX_DATA && length > max_frame_data)
        return REX_YAMUX_HEADER_DATA_TOO_LARGE;
    out->version = data[0];
    out->type = data[1];
    out->flags = read_be16(data + 2U);
    out->stream_id = read_be32(data + 4U);
    out->length = length;
    return REX_YAMUX_HEADER_OK;
}

void rex_yamux_encode_header(rex_u8 out[REX_YAMUX_HEADER_LEN], const rex_yamux_header *header)
{
    out[0] = header->version;
    out[1] = header->type;
    write_be16(out + 2U, header->flags);
    write_be32(out + 4U, header->stream_id);
    write_be32(out + 8U, header->length);
}

static rex_size queue_output_bytes(const rex_yamux *connection)
{
    rex_size pending = connection->pending_count > connection->pending_head
        ? connection->pending_count - connection->pending_head
        : 0U;

    return connection->queued_output_bytes + pending * REX_YAMUX_HEADER_LEN;
}

static rex_yamux_stream_state *find_stream(rex_yamux *connection, rex_u32 stream_id)
{
    rex_u32 index;
    for (index = 0U; index < connection->stream_capacity; ++index) {
        rex_yamux_stream_state *stream = &connection->streams[index];
        if (stream->in_use && stream->id == stream_id)
            return stream;
    }
    return NULL;
}

static const rex_yamux_stream_state *find_stream_const(
    const rex_yamux *connection,
    rex_u32 stream_id
)
{
    rex_u32 index;
    for (index = 0U; index < connection->stream_capacity; ++index) {
        const rex_yamux_stream_state *stream = &connection->streams[index];
        if (stream->in_use && stream->id == stream_id)
            return stream;
    }
    return NULL;
}

static rex_yamux_stream_state *create_stream(rex_yamux *connection, rex_u32 stream_id)
{
    rex_u32 index;
    for (index = 0U; index < connection->stream_capacity; ++index) {
        rex_yamux_stream_state *stream = &connection->streams[index];
        if (!stream->in_use) {
            memset(stream, 0, sizeof(*stream));
            stream->id = stream_id;
            stream->send_window = connection->config.initial_window;
            stream->recv_window = connection->config.initial_window;
            stream->in_use = 1U;
            ++connection->stream_used;
            return stream;
        }
    }
    return NULL;
}

static void remove_stream(rex_yamux *connection, rex_u32 stream_id)
{
    rex_yamux_stream_state *stream = find_stream(connection, stream_id);
    if (stream == NULL)
        return;
    stream->in_use = 0U;
    --connection->stream_used;
}

static void connection_fail(rex_yamux *connection, const char *message);

static rex_bool ensure_events(rex_yamux *connection, rex_error *err)
{
    rex_size capacity;
    rex_yamux_event *events;

    if (connection->event_head == connection->event_count) {
        connection->event_head = 0U;
        connection->event_count = 0U;
    }
    if (connection->event_count < connection->event_cap)
        return REX_TRUE;
    if (connection->event_head > 0U) {
        memmove(
            connection->events,
            connection->events + connection->event_head,
            (connection->event_count - connection->event_head)
                * sizeof(*connection->events)
        );
        connection->event_count -= connection->event_head;
        connection->event_head = 0U;
        if (connection->event_count < connection->event_cap)
            return REX_TRUE;
    }
#if defined(REX_YAMUX_TEST)
    if (yamux_test_fail_events) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux event allocation failed");
        return REX_FALSE;
    }
#endif
    capacity = (connection->event_cap == 0U) ? 8U : connection->event_cap * 2U;
    events = (rex_yamux_event *)realloc(
        connection->events,
        capacity * sizeof(*events)
    );
    if (events == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux event allocation failed");
        return REX_FALSE;
    }
    connection->events = events;
    connection->event_cap = capacity;
    return REX_TRUE;
}

static rex_bool ensure_frames(rex_yamux *connection, rex_error *err)
{
    rex_size capacity;
    rex_yamux_frame *frames;

    if (connection->frame_head == connection->frame_count) {
        connection->frame_head = 0U;
        connection->frame_count = 0U;
    }
    if (connection->frame_count < connection->frame_cap)
        return REX_TRUE;
    if (connection->frame_head > 0U) {
        memmove(
            connection->frames,
            connection->frames + connection->frame_head,
            (connection->frame_count - connection->frame_head)
                * sizeof(*connection->frames)
        );
        connection->frame_count -= connection->frame_head;
        connection->frame_head = 0U;
        if (connection->frame_count < connection->frame_cap)
            return REX_TRUE;
    }
    capacity = (connection->frame_cap == 0U) ? 8U : connection->frame_cap * 2U;
    frames = (rex_yamux_frame *)realloc(
        connection->frames,
        capacity * sizeof(*frames)
    );
    if (frames == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux frame allocation failed");
        return REX_FALSE;
    }
    connection->frames = frames;
    connection->frame_cap = capacity;
    return REX_TRUE;
}

static rex_bool ensure_pending(rex_yamux *connection, rex_error *err)
{
    rex_size capacity;
    rex_yamux_pending_update *pending;

    if (connection->pending_head == connection->pending_count) {
        connection->pending_head = 0U;
        connection->pending_count = 0U;
    }
    if (connection->pending_count < connection->pending_cap)
        return REX_TRUE;
    if (connection->pending_head > 0U) {
        memmove(
            connection->pending,
            connection->pending + connection->pending_head,
            (connection->pending_count - connection->pending_head)
                * sizeof(*connection->pending)
        );
        connection->pending_count -= connection->pending_head;
        connection->pending_head = 0U;
        if (connection->pending_count < connection->pending_cap)
            return REX_TRUE;
    }
    capacity = (connection->pending_cap == 0U) ? 8U : connection->pending_cap * 2U;
    pending = (rex_yamux_pending_update *)realloc(
        connection->pending,
        capacity * sizeof(*pending)
    );
    if (pending == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux pending update allocation failed");
        return REX_FALSE;
    }
    connection->pending = pending;
    connection->pending_cap = capacity;
    return REX_TRUE;
}

static rex_bool emit_event(
    rex_yamux *connection,
    rex_yamux_event_type type,
    rex_u32 stream_id
)
{
    rex_yamux_event *event;

    if (!ensure_events(connection, NULL))
        return REX_FALSE;
    event = &connection->events[connection->event_count];
    memset(event, 0, sizeof(*event));
    event->type = type;
    event->stream_id = stream_id;
    ++connection->event_count;
    return REX_TRUE;
}

static rex_bool emit_data(
    rex_yamux *connection,
    rex_u32 stream_id,
    const rex_u8 *data,
    rex_size len
)
{
    rex_yamux_event *event;
    rex_u8 *copy = NULL;

    if (!ensure_events(connection, NULL))
        return REX_FALSE;
    if (len != 0U) {
#if defined(REX_YAMUX_TEST)
        if (yamux_test_fail_data)
            return REX_FALSE;
#endif
        copy = (rex_u8 *)malloc(len);
        if (copy == NULL)
            return REX_FALSE;
        memcpy(copy, data, len);
    }
    event = &connection->events[connection->event_count];
    memset(event, 0, sizeof(*event));
    event->type = REX_YAMUX_EV_STREAM_DATA;
    event->stream_id = stream_id;
    event->len = len;
    event->data = copy;
    ++connection->event_count;
    return REX_TRUE;
}

static rex_bool emit_ping(
    rex_yamux *connection,
    rex_yamux_event_type type,
    rex_u32 value
)
{
    rex_yamux_event *event;

    if (!ensure_events(connection, NULL))
        return REX_FALSE;
    event = &connection->events[connection->event_count];
    memset(event, 0, sizeof(*event));
    event->type = type;
    event->ping_value = value;
    ++connection->event_count;
    return REX_TRUE;
}

static void connection_fail(rex_yamux *connection, const char *message)
{
    if (connection->failed)
        return;
    connection->failed = REX_TRUE;
    connection->closed = REX_TRUE;
    rex_strlcpy(connection->last_error, message, sizeof(connection->last_error));
    rex_buf_clear(&connection->input);
    rex_yamux_discard_output(connection);
    /* failed/last_error are authoritative; the event is best-effort and
       may itself require allocation. */
    emit_event(connection, REX_YAMUX_EV_ERROR, 0U);
}

rex_yamux *rex_yamux_create(
    rex_yamux_mode mode,
    const rex_yamux_config *config,
    rex_error *err
)
{
    rex_yamux *connection;
    rex_yamux_config defaults;

    rex_yamux_default_config(&defaults);
    connection = (rex_yamux *)calloc(1U, sizeof(*connection));
    if (connection == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux allocation failed");
        return NULL;
    }
    connection->mode = mode;
    connection->config = (config != NULL) ? *config : defaults;
    if (connection->config.initial_window == 0U)
        connection->config.initial_window = REX_YAMUX_INITIAL_WINDOW;
    if (connection->config.max_frame_data == 0U
        || connection->config.max_frame_data > REX_YAMUX_MAX_FRAME_DATA) {
        connection->config.max_frame_data = REX_YAMUX_MAX_FRAME_DATA;
    }
    if (connection->config.max_streams == 0U)
        connection->config.max_streams = REX_YAMUX_DEFAULT_MAX_STREAMS;
    if (connection->config.max_output_bytes
        < (rex_size)REX_YAMUX_HEADER_LEN + connection->config.max_frame_data) {
        connection->config.max_output_bytes =
            (rex_size)REX_YAMUX_HEADER_LEN + connection->config.max_frame_data;
    }
    connection->stream_capacity = connection->config.max_streams;
    connection->streams = (rex_yamux_stream_state *)calloc(
        connection->stream_capacity,
        sizeof(*connection->streams)
    );
    if (connection->streams == NULL) {
        free(connection);
        rex_error_set(err, REX_ERR_NOMEM, "yamux stream table allocation failed");
        return NULL;
    }
    rex_buf_init(&connection->input);
    connection->next_stream_id = (mode == REX_YAMUX_MODE_CLIENT) ? 1U : 2U;
    return connection;
}

void rex_yamux_destroy(rex_yamux *connection)
{
    rex_size index;

    if (connection == NULL)
        return;
    for (index = connection->event_head; index < connection->event_count; ++index)
        free(connection->events[index].data);
    for (index = connection->frame_head; index < connection->frame_count; ++index)
        free(connection->frames[index].body);
    free(connection->events);
    free(connection->frames);
    free(connection->pending);
    free(connection->streams);
    rex_buf_free(&connection->input);
    free(connection);
}

static rex_bool can_queue_bytes(const rex_yamux *connection, rex_size frame_bytes)
{
    rex_size queued = queue_output_bytes(connection);

    return queued <= connection->config.max_output_bytes
        && frame_bytes <= connection->config.max_output_bytes - queued;
}

static rex_bool can_queue_frame(const rex_yamux *connection, rex_size payload_len)
{
    return can_queue_bytes(
        connection,
        (rex_size)REX_YAMUX_HEADER_LEN + payload_len
    );
}

static rex_result queue_pending_update(
    rex_yamux *connection,
    rex_u32 stream_id,
    rex_u32 delta,
    rex_error *err
)
{
    rex_size index;

    for (index = connection->pending_head; index < connection->pending_count; ++index) {
        if (connection->pending[index].id == stream_id) {
            if (connection->pending[index].delta > 0xFFFFFFFFU - delta) {
                connection_fail(connection, "pending window update overflow");
                return REX_ERR_INVALID;
            }
            connection->pending[index].delta += delta;
            return REX_OK;
        }
    }
    if (!can_queue_frame(connection, 0U)) {
        connection_fail(connection, "output buffer limit exceeded");
        return REX_ERR_AGAIN;
    }
    if (!ensure_pending(connection, err))
        return REX_ERR_NOMEM;
    connection->pending[connection->pending_count].id = stream_id;
    connection->pending[connection->pending_count].delta = delta;
    ++connection->pending_count;
    return REX_OK;
}

static rex_result queue_frame(
    rex_yamux *connection,
    rex_u8 type,
    rex_u16 flags,
    rex_u32 stream_id,
    rex_u32 length,
    const rex_u8 *payload,
    rex_error *err
)
{
    rex_yamux_frame *frame;
    rex_yamux_header header;
    rex_size payload_len;

    if (connection->failed)
        return REX_ERR_CLOSED;
    if (type == (rex_u8)REX_YAMUX_WINDOW_UPDATE && flags == 0U)
        return queue_pending_update(connection, stream_id, length, err);
    payload_len = (type == (rex_u8)REX_YAMUX_DATA) ? (rex_size)length : 0U;
    if (!can_queue_frame(connection, payload_len)) {
        connection_fail(connection, "output buffer limit exceeded");
        return REX_ERR_AGAIN;
    }
    if (!ensure_frames(connection, err))
        return REX_ERR_NOMEM;
    frame = &connection->frames[connection->frame_count];
    memset(frame, 0, sizeof(*frame));
    header.version = REX_YAMUX_VERSION;
    header.type = type;
    header.flags = flags;
    header.stream_id = stream_id;
    header.length = length;
    rex_yamux_encode_header(frame->header, &header);
    frame->body_len = payload_len;
    if (payload_len != 0U) {
        frame->body = (rex_u8 *)malloc(payload_len);
        if (frame->body == NULL) {
            rex_error_set(err, REX_ERR_NOMEM, "yamux frame body allocation failed");
            return REX_ERR_NOMEM;
        }
        memcpy(frame->body, payload, payload_len);
    }
    ++connection->frame_count;
    connection->queued_output_bytes += (rex_size)REX_YAMUX_HEADER_LEN + payload_len;
    return REX_OK;
}

static rex_bool valid_peer_stream_id(const rex_yamux *connection, rex_u32 stream_id)
{
    rex_bool odd;

    if (stream_id == 0U)
        return REX_FALSE;
    odd = (stream_id & 1U) != 0U;
    return connection->mode == REX_YAMUX_MODE_CLIENT ? !odd : odd;
}

static rex_bool send_ack(rex_yamux *connection, rex_u32 stream_id, rex_error *err)
{
    return queue_frame(
               connection,
               (rex_u8)REX_YAMUX_WINDOW_UPDATE,
               (rex_u16)REX_YAMUX_FLAG_ACK,
               stream_id,
               0U,
               NULL,
               err
           )
           == REX_OK;
}

static rex_bool accept_syn(
    rex_yamux *connection,
    const rex_yamux_header *header,
    rex_error *err
)
{
    if (find_stream(connection, header->stream_id) != NULL) {
        connection_fail(connection, "duplicate stream");
        return REX_FALSE;
    }
    if (!valid_peer_stream_id(connection, header->stream_id)) {
        connection_fail(connection, "invalid inbound stream id");
        return REX_FALSE;
    }
    if (connection->stream_used >= connection->stream_capacity) {
        return queue_frame(
                   connection,
                   (rex_u8)REX_YAMUX_DATA,
                   (rex_u16)REX_YAMUX_FLAG_RST,
                   header->stream_id,
                   0U,
                   NULL,
                   err
               )
               == REX_OK;
    }
    if (create_stream(connection, header->stream_id) == NULL) {
        connection_fail(connection, "duplicate stream");
        return REX_FALSE;
    }
    if (!emit_event(connection, REX_YAMUX_EV_STREAM_OPENED, header->stream_id)) {
        connection_fail(connection, "event allocation failed");
        return REX_FALSE;
    }
    return send_ack(connection, header->stream_id, err);
}

static rex_bool close_from_peer(
    rex_yamux *connection,
    rex_yamux_stream_state *stream
)
{
    if (!stream->fin_received) {
        stream->fin_received = 1U;
        if (!emit_event(connection, REX_YAMUX_EV_STREAM_CLOSED, stream->id)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
    }
    if (stream->fin_sent)
        remove_stream(connection, stream->id);
    return REX_TRUE;
}

static rex_bool has_flag(rex_u16 flags, rex_yamux_flag flag)
{
    return (flags & (rex_u16)flag) != 0U;
}

static rex_bool handle_data(
    rex_yamux *connection,
    const rex_yamux_header *header,
    const rex_u8 *payload,
    rex_size payload_len,
    rex_error *err
)
{
    rex_yamux_stream_state *stream;

    if (header->stream_id == 0U) {
        connection_fail(connection, "data frame with zero stream id");
        return REX_FALSE;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_SYN)
        && !accept_syn(connection, header, err))
        return REX_FALSE;
    stream = find_stream(connection, header->stream_id);
    if (stream == NULL)
        return REX_TRUE;
    if (has_flag(header->flags, REX_YAMUX_FLAG_RST)) {
        if (!emit_event(connection, REX_YAMUX_EV_STREAM_RESET, header->stream_id)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
        remove_stream(connection, header->stream_id);
        return REX_TRUE;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_ACK))
        stream->acked = 1U;
    if (payload_len != 0U) {
        if (stream->fin_received) {
            connection_fail(connection, "data received after stream FIN");
            return REX_FALSE;
        }
        if (header->length > stream->recv_window) {
            connection_fail(connection, "receive window exceeded");
            return REX_FALSE;
        }
        stream->recv_window -= header->length;
        stream->unconsumed += header->length;
        if (!emit_data(connection, header->stream_id, payload, payload_len)) {
            connection_fail(connection, "event data allocation failed");
            return REX_FALSE;
        }
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_FIN))
        return close_from_peer(connection, stream);
    return REX_TRUE;
}

static rex_bool handle_window_update(
    rex_yamux *connection,
    const rex_yamux_header *header,
    rex_error *err
)
{
    rex_yamux_stream_state *stream;

    if (header->stream_id == 0U) {
        connection_fail(connection, "window update with zero stream id");
        return REX_FALSE;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_SYN)
        && !accept_syn(connection, header, err))
        return REX_FALSE;
    stream = find_stream(connection, header->stream_id);
    if (stream == NULL)
        return REX_TRUE;
    if (has_flag(header->flags, REX_YAMUX_FLAG_RST)) {
        if (!emit_event(connection, REX_YAMUX_EV_STREAM_RESET, header->stream_id)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
        remove_stream(connection, header->stream_id);
        return REX_TRUE;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_ACK))
        stream->acked = 1U;
    if (header->length != 0U) {
        rex_u32 previous;
        if (stream->send_window > 0xFFFFFFFFU - header->length) {
            connection_fail(connection, "send window overflow");
            return REX_FALSE;
        }
        previous = stream->send_window;
        stream->send_window += header->length;
        if (previous == 0U
            && !emit_event(
                   connection,
                   REX_YAMUX_EV_STREAM_WRITABLE,
                   header->stream_id
               )) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_FIN))
        return close_from_peer(connection, stream);
    return REX_TRUE;
}

static rex_bool handle_ping(
    rex_yamux *connection,
    const rex_yamux_header *header,
    rex_error *err
)
{
    if (has_flag(header->flags, REX_YAMUX_FLAG_ACK)) {
        if (!emit_ping(connection, REX_YAMUX_EV_PING_ACK, header->length)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
        return REX_TRUE;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_SYN)) {
        if (!emit_ping(connection, REX_YAMUX_EV_PING, header->length)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
        return queue_frame(
                   connection,
                   (rex_u8)REX_YAMUX_PING,
                   (rex_u16)REX_YAMUX_FLAG_ACK,
                   0U,
                   header->length,
                   NULL,
                   err
               )
               == REX_OK;
    }
    connection_fail(connection, "ping frame without SYN or ACK");
    return REX_FALSE;
}

static rex_bool handle_frame(
    rex_yamux *connection,
    const rex_yamux_header *header,
    const rex_u8 *payload,
    rex_size payload_len,
    rex_error *err
)
{
    switch (header->type) {
    case REX_YAMUX_DATA:
        return handle_data(connection, header, payload, payload_len, err);
    case REX_YAMUX_WINDOW_UPDATE:
        return handle_window_update(connection, header, err);
    case REX_YAMUX_PING:
        return handle_ping(connection, header, err);
    case REX_YAMUX_GO_AWAY:
        connection->closed = REX_TRUE;
        if (!emit_event(connection, REX_YAMUX_EV_CONNECTION_CLOSED, 0U)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
        return REX_TRUE;
    }
    connection_fail(connection, "invalid frame type");
    return REX_FALSE;
}

static void process_input(rex_yamux *connection)
{
    while (!connection->failed
           && connection->input.len >= REX_YAMUX_HEADER_LEN) {
        rex_yamux_header header;
        rex_yamux_header_result decoded;
        rex_size payload_len;
        rex_size frame_len;

        decoded = rex_yamux_decode_header(
            connection->input.data,
            REX_YAMUX_HEADER_LEN,
            connection->config.max_frame_data,
            &header
        );
        if (decoded != REX_YAMUX_HEADER_OK) {
            connection_fail(connection, "invalid frame header");
            return;
        }
        payload_len = (header.type == (rex_u8)REX_YAMUX_DATA)
                          ? (rex_size)header.length
                          : 0U;
        frame_len = (rex_size)REX_YAMUX_HEADER_LEN + payload_len;
        if (connection->input.len < frame_len)
            break;
        if (!handle_frame(
                connection,
                &header,
                connection->input.data + REX_YAMUX_HEADER_LEN,
                payload_len,
                NULL
            )) {
            if (!connection->failed)
                connection_fail(connection, "yamux frame handling failed");
            return;
        }
        rex_buf_consume(&connection->input, frame_len);
    }
}

rex_result rex_yamux_input(
    rex_yamux *connection,
    const rex_u8 *data,
    rex_size len,
    rex_error *err
)
{
    rex_result result;

    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "yamux connection is null");
        return REX_ERR_INVALID;
    }
    if (connection->failed || len == 0U)
        return REX_OK;
    result = rex_buf_append(&connection->input, data, len, err);
    if (result != REX_OK)
        return result;
    process_input(connection);
    if (connection->failed) {
        rex_error_set(err, REX_ERR_INVALID, connection->last_error);
        return REX_ERR_INVALID;
    }
    return REX_OK;
}

rex_result rex_yamux_open_stream(rex_yamux *connection, rex_u32 *stream_id, rex_error *err)
{
    rex_u32 id;
    rex_result result;

    if (connection == NULL || stream_id == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux open request");
        return REX_ERR_INVALID;
    }
    if (connection->closed || connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection is closed");
        return REX_ERR_CLOSED;
    }
    if (connection->stream_used >= connection->stream_capacity) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux stream capacity reached");
        return REX_ERR_AGAIN;
    }
    if (connection->next_stream_id == 0U
        || connection->next_stream_id > 0xFFFFFFFDU) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux stream id exhausted");
        return REX_ERR_AGAIN;
    }
    id = connection->next_stream_id;
    connection->next_stream_id += 2U;
    if (create_stream(connection, id) == NULL) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux stream table is full");
        return REX_ERR_AGAIN;
    }
    result = queue_frame(
        connection,
        (rex_u8)REX_YAMUX_DATA,
        (rex_u16)REX_YAMUX_FLAG_SYN,
        id,
        0U,
        NULL,
        err
    );
    if (result != REX_OK) {
        remove_stream(connection, id);
        return result;
    }
    *stream_id = id;
    return REX_OK;
}

rex_result rex_yamux_write_stream(
    rex_yamux *connection,
    rex_u32 stream_id,
    const rex_u8 *data,
    rex_size len,
    rex_size *accepted,
    rex_error *err
)
{
    rex_yamux_stream_state *stream;
    rex_size required_frames;
    rex_size required_output;
    rex_size offset;
    rex_result result;

    if (accepted != NULL)
        *accepted = 0U;
    if (connection == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux write");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    stream = find_stream(connection, stream_id);
    if (stream == NULL || stream->fin_sent) {
        rex_error_set(err, REX_ERR_INVALID, "unknown or closed yamux stream");
        return REX_ERR_INVALID;
    }
    if (len == 0U)
        return REX_OK;
    if (len > (rex_size)stream->send_window) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux send window is full");
        return REX_ERR_AGAIN;
    }
    required_frames =
        (len + (rex_size)connection->config.max_frame_data - 1U)
        / (rex_size)connection->config.max_frame_data;
    required_output = len + required_frames * REX_YAMUX_HEADER_LEN;
    if (!can_queue_bytes(connection, required_output)) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux output limit reached");
        return REX_ERR_AGAIN;
    }
    offset = 0U;
    while (offset < len) {
        rex_size chunk = len - offset;
        if (chunk > (rex_size)connection->config.max_frame_data)
            chunk = (rex_size)connection->config.max_frame_data;
        result = queue_frame(
            connection,
            (rex_u8)REX_YAMUX_DATA,
            0U,
            stream_id,
            (rex_u32)chunk,
            data + offset,
            err
        );
        if (result != REX_OK)
            return result;
        stream->send_window -= (rex_u32)chunk;
        offset += chunk;
    }
    if (accepted != NULL)
        *accepted = len;
    return REX_OK;
}

rex_result rex_yamux_finish_stream(rex_yamux *connection, rex_u32 stream_id, rex_error *err)
{
    rex_yamux_stream_state *stream;
    rex_result result;

    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "yamux connection is null");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    stream = find_stream(connection, stream_id);
    if (stream == NULL || stream->fin_sent) {
        rex_error_set(err, REX_ERR_INVALID, "unknown or closed yamux stream");
        return REX_ERR_INVALID;
    }
    result = queue_frame(
        connection,
        (rex_u8)REX_YAMUX_DATA,
        (rex_u16)REX_YAMUX_FLAG_FIN,
        stream_id,
        0U,
        NULL,
        err
    );
    if (result != REX_OK)
        return result;
    stream->fin_sent = 1U;
    if (stream->fin_received)
        remove_stream(connection, stream_id);
    return REX_OK;
}

rex_result rex_yamux_reset_stream(rex_yamux *connection, rex_u32 stream_id, rex_error *err)
{
    rex_result result;

    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "yamux connection is null");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    if (find_stream(connection, stream_id) == NULL) {
        /* A FIN or RST can retire a stream before the caller resets it.
           The broker's yamux drops late frames for dropped streams instead
           of treating them as protocol errors. */
        return REX_OK;
    }
    result = queue_frame(
        connection,
        (rex_u8)REX_YAMUX_DATA,
        (rex_u16)REX_YAMUX_FLAG_RST,
        stream_id,
        0U,
        NULL,
        err
    );
    if (result != REX_OK)
        return result;
    remove_stream(connection, stream_id);
    return REX_OK;
}

rex_result rex_yamux_consume_stream(
    rex_yamux *connection,
    rex_u32 stream_id,
    rex_size len,
    rex_error *err
)
{
    rex_yamux_stream_state *stream;
    rex_u32 consumed;

    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "yamux connection is null");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    stream = find_stream(connection, stream_id);
    if (stream == NULL) {
        /* A FIN or RST can retire the stream while its data event is still
           queued; there is no window left to credit. */
        return REX_OK;
    }
    if (len == 0U || stream->unconsumed == 0U)
        return REX_OK;
    consumed = (rex_u32)((len < (rex_size)stream->unconsumed) ? len : (rex_size)stream->unconsumed);
    stream->unconsumed -= consumed;
    stream->pending_update += consumed;
    if (stream->pending_update >= connection->config.initial_window / 2U) {
        rex_u32 delta = stream->pending_update;
        stream->pending_update = 0U;
        if (stream->recv_window > 0xFFFFFFFFU - delta) {
            connection_fail(connection, "receive window overflow");
            rex_error_set(err, REX_ERR_INVALID, "receive window overflow");
            return REX_ERR_INVALID;
        }
        stream->recv_window += delta;
        return queue_frame(
            connection,
            (rex_u8)REX_YAMUX_WINDOW_UPDATE,
            0U,
            stream_id,
            delta,
            NULL,
            err
        );
    }
    return REX_OK;
}

rex_result rex_yamux_ping(rex_yamux *connection, rex_u32 value, rex_error *err)
{
    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "yamux connection is null");
        return REX_ERR_INVALID;
    }
    if (connection->closed || connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection is closed");
        return REX_ERR_CLOSED;
    }
    return queue_frame(
        connection,
        (rex_u8)REX_YAMUX_PING,
        (rex_u16)REX_YAMUX_FLAG_SYN,
        0U,
        value,
        NULL,
        err
    );
}

int rex_yamux_next_event(rex_yamux *connection, rex_yamux_event *event)
{
    if (connection == NULL || event == NULL || connection->event_head == connection->event_count)
        return 0;
    *event = connection->events[connection->event_head];
    connection->events[connection->event_head].data = NULL;
    connection->events[connection->event_head].len = 0U;
    ++connection->event_head;
    return 1;
}

void rex_yamux_event_release(rex_yamux_event *event)
{
    if (event == NULL)
        return;
    free(event->data);
    event->data = NULL;
    event->len = 0U;
}

int rex_yamux_next_frame(rex_yamux *connection, rex_yamux_frame *frame)
{
    rex_yamux_header header;
    rex_yamux_pending_update pending;

    if (connection == NULL || frame == NULL)
        return 0;
    if (connection->frame_head < connection->frame_count) {
        *frame = connection->frames[connection->frame_head];
        connection->frames[connection->frame_head].body = NULL;
        connection->frames[connection->frame_head].body_len = 0U;
        ++connection->frame_head;
        connection->queued_output_bytes -= (rex_size)REX_YAMUX_HEADER_LEN + frame->body_len;
        if (connection->frame_head == connection->frame_count) {
            connection->frame_head = 0U;
            connection->frame_count = 0U;
        }
        return 1;
    }
    if (connection->pending_head < connection->pending_count) {
        pending = connection->pending[connection->pending_head];
        ++connection->pending_head;
        memset(frame, 0, sizeof(*frame));
        header.version = REX_YAMUX_VERSION;
        header.type = (rex_u8)REX_YAMUX_WINDOW_UPDATE;
        header.flags = 0U;
        header.stream_id = pending.id;
        header.length = pending.delta;
        rex_yamux_encode_header(frame->header, &header);
        if (connection->pending_head == connection->pending_count) {
            connection->pending_head = 0U;
            connection->pending_count = 0U;
        }
        return 1;
    }
    return 0;
}

void rex_yamux_frame_release(rex_yamux_frame *frame)
{
    if (frame == NULL)
        return;
    free(frame->body);
    frame->body = NULL;
    frame->body_len = 0U;
}

rex_result rex_yamux_take_output(rex_yamux *connection, rex_buf *out, rex_error *err)
{
    rex_yamux_frame frame;
    rex_result result;

    if (connection == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux output request");
        return REX_ERR_INVALID;
    }
    while (rex_yamux_next_frame(connection, &frame)) {
        result = rex_buf_append(out, frame.header, REX_YAMUX_HEADER_LEN, err);
        if (result == REX_OK)
            result = rex_buf_append(out, frame.body, frame.body_len, err);
        rex_yamux_frame_release(&frame);
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

rex_bool rex_yamux_closed(const rex_yamux *connection)
{
    return connection != NULL ? connection->closed : REX_TRUE;
}

rex_bool rex_yamux_failed(const rex_yamux *connection)
{
    return connection != NULL ? connection->failed : REX_TRUE;
}

const char *rex_yamux_last_error(const rex_yamux *connection)
{
    return connection != NULL ? connection->last_error : "";
}

rex_bool rex_yamux_has_stream(const rex_yamux *connection, rex_u32 stream_id)
{
    return connection != NULL && find_stream_const(connection, stream_id) != NULL;
}

rex_u32 rex_yamux_stream_count(const rex_yamux *connection)
{
    return connection != NULL ? connection->stream_used : 0U;
}

rex_u32 rex_yamux_send_window(const rex_yamux *connection, rex_u32 stream_id)
{
    const rex_yamux_stream_state *stream = find_stream_const(connection, stream_id);
    return stream != NULL ? stream->send_window : 0U;
}

rex_u32 rex_yamux_recv_window(const rex_yamux *connection, rex_u32 stream_id)
{
    const rex_yamux_stream_state *stream = find_stream_const(connection, stream_id);
    return stream != NULL ? stream->recv_window : 0U;
}

rex_size rex_yamux_output_bytes(const rex_yamux *connection)
{
    return connection != NULL ? queue_output_bytes(connection) : 0U;
}

void rex_yamux_discard_output(rex_yamux *connection)
{
    rex_size index;

    if (connection == NULL)
        return;
    for (index = connection->frame_head; index < connection->frame_count; ++index)
        free(connection->frames[index].body);
    connection->frame_head = 0U;
    connection->frame_count = 0U;
    connection->pending_head = 0U;
    connection->pending_count = 0U;
    connection->queued_output_bytes = 0U;
}

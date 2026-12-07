#include "rex/rex_yamux.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define YAMUX_TRANSIENT_CONTROLS 16U
#define YAMUX_MAX_FRAME_EVENTS 3U

typedef enum {
    YAMUX_SLOT_FREE = 0,
    YAMUX_SLOT_OPEN,
    YAMUX_SLOT_DRAINING
} yamux_slot_state;

typedef struct {
    rex_u32 id;
    rex_u32 send_window;
    rex_u32 recv_window;
    rex_u32 pending_update;
    rex_u32 unconsumed;
    rex_u8 queued_controls;
    rex_u8 fin_queued;
    rex_u8 fin_received;
    rex_u8 slot_state;
} rex_yamux_stream_state;

typedef struct {
    rex_u32 id;
    rex_u32 delta;
} rex_yamux_pending_update;

/* Keep the owner with the queued header: a rejected stream ID can later be
   reused by the peer, and must not steal another stream's control credit. */
typedef struct {
    rex_u8 header[REX_YAMUX_HEADER_LEN];
    rex_u32 owner_slot;
    rex_u8 *body;
    rex_size body_len;
    rex_u8 *allocation;
} rex_yamux_queued_frame;

typedef struct {
    rex_u8 header[REX_YAMUX_HEADER_LEN];
    rex_size header_len;
    rex_yamux_header decoded;
    rex_u8 *payload;
    rex_size payload_len;
    rex_size payload_read;
    rex_bool header_ready;
    rex_bool payload_ready;
} rex_yamux_input_state;

struct rex_yamux {
    rex_yamux_mode mode;
    rex_yamux_config config;
    rex_bool closed;
    rex_bool failed;
    rex_bool terminal_event_emitted;
    char last_error[160];
    rex_u32 next_stream_id;
    rex_yamux_stream_state *streams;
    rex_u32 stream_capacity;
    rex_u32 stream_used;
    rex_yamux_input_state input;
    rex_yamux_event *events;
    rex_size event_head;
    rex_size event_count;
    rex_size event_cap;
    rex_yamux_queued_frame *frames;
    rex_size frame_head;
    rex_size frame_count;
    rex_size frame_cap;
    rex_size frame_offset;
    rex_size queued_output_bytes;
    unsigned transient_controls;
    rex_bool input_blocked;
    rex_yamux_pending_update *pending;
    rex_size pending_head;
    rex_size pending_count;
    rex_size pending_cap;
};

#if defined(REX_YAMUX_TEST)
static int yamux_test_fail_create;
static int yamux_test_fail_events;

void rex_yamux_test_fail_create(int enabled)
{
    yamux_test_fail_create = enabled;
}
static int yamux_test_fail_data;
static int yamux_test_fail_frames;
static int yamux_test_fail_pending;

void rex_yamux_test_fail_events(int enabled)
{
    yamux_test_fail_events = enabled;
}

void rex_yamux_test_fail_data(int enabled)
{
    yamux_test_fail_data = enabled;
}

void rex_yamux_test_fail_frames(int enabled)
{
    yamux_test_fail_frames = enabled;
}

void rex_yamux_test_fail_pending(int enabled)
{
    yamux_test_fail_pending = enabled;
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
        if (stream->slot_state == YAMUX_SLOT_OPEN && stream->id == stream_id)
            return stream;
    }
    return NULL;
}

#if defined(REX_YAMUX_TEST)
rex_result rex_yamux_test_set_receive_state(
    rex_yamux *connection,
    rex_u32 stream_id,
    rex_u32 window,
    rex_u32 pending_update,
    rex_u32 unconsumed
)
{
    rex_yamux_stream_state *stream = connection != NULL ? find_stream(connection, stream_id) : NULL;

    if (stream == NULL)
        return REX_ERR_INVALID;
    stream->recv_window = window;
    stream->pending_update = pending_update;
    stream->unconsumed = unconsumed;
    return REX_OK;
}

rex_result rex_yamux_test_set_pending_delta(rex_yamux *connection, rex_u32 stream_id, rex_u32 delta)
{
    rex_size index;

    if (connection == NULL)
        return REX_ERR_INVALID;
    for (index = connection->pending_head; index < connection->pending_count; ++index) {
        if (connection->pending[index].id == stream_id) {
            connection->pending[index].delta = delta;
            return REX_OK;
        }
    }
    return REX_ERR_INVALID;
}
#endif

static const rex_yamux_stream_state *
find_stream_const(const rex_yamux *connection, rex_u32 stream_id)
{
    rex_u32 index;

    if (connection == NULL)
        return NULL;
    for (index = 0U; index < connection->stream_capacity; ++index) {
        const rex_yamux_stream_state *stream = &connection->streams[index];
        if (stream->slot_state == YAMUX_SLOT_OPEN && stream->id == stream_id)
            return stream;
    }
    return NULL;
}

static rex_yamux_stream_state *create_stream(rex_yamux *connection, rex_u32 stream_id)
{
    rex_u32 index;
    for (index = 0U; index < connection->stream_capacity; ++index) {
        rex_yamux_stream_state *stream = &connection->streams[index];
        if (stream->slot_state == YAMUX_SLOT_FREE) {
            memset(stream, 0, sizeof(*stream));
            stream->id = stream_id;
            stream->send_window = connection->config.initial_window;
            stream->recv_window = connection->config.initial_window;
            stream->slot_state = YAMUX_SLOT_OPEN;
            ++connection->stream_used;
            return stream;
        }
    }
    return NULL;
}

/* A locally closed stream keeps its mux slot until its accepted control
   frames leave the queue. This bounds header storage under stream churn. */
static rex_yamux_stream_state *find_control_owner(rex_yamux *connection, rex_u32 id)
{
    rex_u32 index;

    for (index = 0U; index < connection->stream_capacity; ++index) {
        rex_yamux_stream_state *stream = &connection->streams[index];
        if (stream->slot_state != YAMUX_SLOT_FREE && stream->id == id)
            return stream;
    }
    return NULL;
}

static void remove_stream(rex_yamux *connection, rex_u32 stream_id)
{
    rex_yamux_stream_state *stream = find_stream(connection, stream_id);
    rex_size read;
    rex_size write;

    if (stream == NULL)
        return;
    /* A closed stream needs no further receive credit. */
    write = connection->pending_head;
    for (read = write; read < connection->pending_count; ++read) {
        if (connection->pending[read].id != stream_id)
            connection->pending[write++] = connection->pending[read];
    }
    connection->pending_count = write;
    if (stream->queued_controls != 0U) {
        stream->slot_state = YAMUX_SLOT_DRAINING;
    } else {
        stream->slot_state = YAMUX_SLOT_FREE;
        --connection->stream_used;
    }
}

static void connection_fail(rex_yamux *connection, const char *message);

static rex_bool ensure_events(rex_yamux *connection, rex_size needed, rex_error *err)
{
    rex_size capacity;
    rex_yamux_event *events;

    if (needed == 0U)
        needed = 1U;
    if (connection->event_head == connection->event_count) {
        connection->event_head = 0U;
        connection->event_count = 0U;
    } else if (connection->event_head > 0U) {
        memmove(
            connection->events,
            connection->events + connection->event_head,
            (connection->event_count - connection->event_head) * sizeof(*connection->events)
        );
        connection->event_count -= connection->event_head;
        connection->event_head = 0U;
    }
    if (connection->event_cap - connection->event_count >= needed)
        return REX_TRUE;
#if defined(REX_YAMUX_TEST)
    if (yamux_test_fail_events) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux event allocation failed");
        return REX_FALSE;
    }
#endif
    capacity = (connection->event_cap == 0U) ? 8U : connection->event_cap * 2U;
    if (capacity < connection->event_count + needed)
        capacity = connection->event_count + needed;
    events = (rex_yamux_event *)realloc(connection->events, capacity * sizeof(*events));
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
    rex_yamux_queued_frame *frames;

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
            (connection->frame_count - connection->frame_head) * sizeof(*connection->frames)
        );
        connection->frame_count -= connection->frame_head;
        connection->frame_head = 0U;
        if (connection->frame_count < connection->frame_cap)
            return REX_TRUE;
    }
#if defined(REX_YAMUX_TEST)
    if (yamux_test_fail_frames) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux frame allocation failed");
        return REX_FALSE;
    }
#endif
    capacity = (connection->frame_cap == 0U) ? 8U : connection->frame_cap * 2U;
    frames = (rex_yamux_queued_frame *)realloc(connection->frames, capacity * sizeof(*frames));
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
            (connection->pending_count - connection->pending_head) * sizeof(*connection->pending)
        );
        connection->pending_count -= connection->pending_head;
        connection->pending_head = 0U;
        if (connection->pending_count < connection->pending_cap)
            return REX_TRUE;
    }
#if defined(REX_YAMUX_TEST)
    if (yamux_test_fail_pending) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux pending update allocation failed");
        return REX_FALSE;
    }
#endif
    capacity = (connection->pending_cap == 0U) ? 8U : connection->pending_cap * 2U;
    pending = (rex_yamux_pending_update *)realloc(connection->pending, capacity * sizeof(*pending));
    if (pending == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux pending update allocation failed");
        return REX_FALSE;
    }
    connection->pending = pending;
    connection->pending_cap = capacity;
    return REX_TRUE;
}

static rex_bool emit_event(rex_yamux *connection, rex_yamux_event_type type, rex_u32 stream_id)
{
    rex_yamux_event *event;

    if (!ensure_events(connection, 1U, NULL))
        return REX_FALSE;
    event = &connection->events[connection->event_count];
    memset(event, 0, sizeof(*event));
    event->type = type;
    event->stream_id = stream_id;
    ++connection->event_count;
    return REX_TRUE;
}

static rex_bool emit_data(rex_yamux *connection, rex_u32 stream_id, rex_u8 *data, rex_size len)
{
    rex_yamux_event *event;

    if (!ensure_events(connection, 1U, NULL))
        return REX_FALSE;
    event = &connection->events[connection->event_count];
    memset(event, 0, sizeof(*event));
    event->type = REX_YAMUX_EV_STREAM_DATA;
    event->stream_id = stream_id;
    event->len = len;
    event->data = data;
    ++connection->event_count;
    return REX_TRUE;
}

static rex_bool emit_ping(rex_yamux *connection, rex_yamux_event_type type, rex_u32 value)
{
    rex_yamux_event *event;

    if (!ensure_events(connection, 1U, NULL))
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
    free(connection->input.payload);
    connection->input.payload = NULL;
    connection->input.payload_len = 0U;
    connection->input.payload_read = 0U;
    connection->input.header_len = 0U;
    connection->input.header_ready = REX_FALSE;
    connection->input.payload_ready = REX_FALSE;
    connection->input_blocked = REX_FALSE;
    rex_yamux_discard_output(connection);
    /* failed/last_error are authoritative; the event is best-effort. If the
       event ring is full, next_event synthesizes the terminal ERROR. */
    if (emit_event(connection, REX_YAMUX_EV_ERROR, 0U))
        connection->terminal_event_emitted = REX_TRUE;
}

rex_yamux *rex_yamux_create(rex_yamux_mode mode, const rex_yamux_config *config, rex_error *err)
{
    rex_yamux *connection;
    rex_yamux_config defaults;

#if defined(REX_YAMUX_TEST)
    if (yamux_test_fail_create) {
        yamux_test_fail_create = 0;
        rex_error_set(err, REX_ERR_NOMEM, "injected yamux allocation failure");
        return NULL;
    }
#endif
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
    connection->streams =
        (rex_yamux_stream_state *)calloc(connection->stream_capacity, sizeof(*connection->streams));
    if (connection->streams == NULL) {
        free(connection);
        rex_error_set(err, REX_ERR_NOMEM, "yamux stream table allocation failed");
        return NULL;
    }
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
        free(connection->frames[index].allocation);
    free(connection->events);
    free(connection->frames);
    free(connection->pending);
    free(connection->streams);
    free(connection->input.payload);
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
    return can_queue_bytes(connection, (rex_size)REX_YAMUX_HEADER_LEN + payload_len);
}

static rex_result
queue_pending_update(rex_yamux *connection, rex_u32 stream_id, rex_u32 delta, rex_error *err)
{
    rex_size index;

    for (index = connection->pending_head; index < connection->pending_count; ++index) {
        if (connection->pending[index].id == stream_id) {
            if (connection->pending[index].delta > 0xFFFFFFFFU - delta) {
                connection_fail(connection, "pending window update overflow");
                rex_error_set(err, REX_ERR_INVALID, "pending window update overflow");
                return REX_ERR_INVALID;
            }
            connection->pending[index].delta += delta;
            return REX_OK;
        }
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
    rex_yamux_queued_frame *frame;
    rex_yamux_header header;
    rex_size payload_len;
    rex_yamux_stream_state *owner = NULL;

    if (connection->failed)
        return REX_ERR_CLOSED;
    if (type == (rex_u8)REX_YAMUX_WINDOW_UPDATE && flags == 0U)
        return queue_pending_update(connection, stream_id, length, err);
    payload_len = (type == (rex_u8)REX_YAMUX_DATA) ? (rex_size)length : 0U;
    if (payload_len != 0U) {
        if (!can_queue_frame(connection, payload_len)) {
            rex_error_set(err, REX_ERR_AGAIN, "yamux output limit reached");
            return REX_ERR_AGAIN;
        }
    } else {
        owner = stream_id != 0U ? find_control_owner(connection, stream_id) : NULL;
        if (owner == NULL
            && (connection->transient_controls >= YAMUX_TRANSIENT_CONTROLS
                || connection->pending_head < connection->pending_count)) {
            rex_error_set(err, REX_ERR_AGAIN, "yamux control queue is full");
            return REX_ERR_AGAIN;
        }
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
        /* Copied writes also keep one contiguous wire span, so direct
           socket output need not send a separate tiny DATA header. */
        frame->allocation = (rex_u8 *)malloc(REX_YAMUX_HEADER_LEN + payload_len);
        if (frame->allocation == NULL) {
            rex_error_set(err, REX_ERR_NOMEM, "yamux frame body allocation failed");
            return REX_ERR_NOMEM;
        }
        frame->body = frame->allocation + REX_YAMUX_HEADER_LEN;
        memcpy(frame->allocation, frame->header, REX_YAMUX_HEADER_LEN);
        memcpy(frame->body, payload, payload_len);
    }
    if (payload_len == 0U) {
        if (owner != NULL) {
            frame->owner_slot = (rex_u32)(owner - connection->streams) + 1U;
            ++owner->queued_controls;
        } else {
            ++connection->transient_controls;
        }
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

static rex_bool accept_syn(rex_yamux *connection, const rex_yamux_header *header, rex_error *err)
{
    if (find_control_owner(connection, header->stream_id) != NULL) {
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

static rex_bool close_from_peer(rex_yamux *connection, rex_yamux_stream_state *stream)
{
    if (!stream->fin_received) {
        stream->fin_received = 1U;
        if (!emit_event(connection, REX_YAMUX_EV_STREAM_CLOSED, stream->id)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
    }
    if (stream->fin_queued)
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
    rex_u8 *payload,
    rex_size payload_len,
    rex_error *err
)
{
    rex_yamux_stream_state *stream;

    if (header->stream_id == 0U) {
        connection_fail(connection, "data frame with zero stream id");
        return REX_FALSE;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_SYN) && !accept_syn(connection, header, err))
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
        /* The DATA event now owns the system-allocated chunk. */
        connection->input.payload = NULL;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_FIN))
        return close_from_peer(connection, stream);
    return REX_TRUE;
}

static rex_bool
handle_window_update(rex_yamux *connection, const rex_yamux_header *header, rex_error *err)
{
    rex_yamux_stream_state *stream;

    if (header->stream_id == 0U) {
        connection_fail(connection, "window update with zero stream id");
        return REX_FALSE;
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_SYN) && !accept_syn(connection, header, err))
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
    if (header->length != 0U) {
        rex_u32 previous;
        if (stream->send_window > 0xFFFFFFFFU - header->length) {
            connection_fail(connection, "send window overflow");
            return REX_FALSE;
        }
        previous = stream->send_window;
        stream->send_window += header->length;
        if (previous == 0U
            && !emit_event(connection, REX_YAMUX_EV_STREAM_WRITABLE, header->stream_id)) {
            connection_fail(connection, "event allocation failed");
            return REX_FALSE;
        }
    }
    if (has_flag(header->flags, REX_YAMUX_FLAG_FIN))
        return close_from_peer(connection, stream);
    return REX_TRUE;
}

static rex_bool handle_ping(rex_yamux *connection, const rex_yamux_header *header, rex_error *err)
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
    rex_u8 *payload,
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

static rex_bool frame_needs_control(const rex_yamux_header *header)
{
    return (header->type == (rex_u8)REX_YAMUX_PING && has_flag(header->flags, REX_YAMUX_FLAG_SYN)
            && !has_flag(header->flags, REX_YAMUX_FLAG_ACK))
           || ((header->type == (rex_u8)REX_YAMUX_DATA
                || header->type == (rex_u8)REX_YAMUX_WINDOW_UPDATE)
               && has_flag(header->flags, REX_YAMUX_FLAG_SYN));
}

static rex_bool control_output_blocked(const rex_yamux *connection, const rex_yamux_header *header)
{
    if (!frame_needs_control(header))
        return REX_FALSE;
    if (connection->pending_head < connection->pending_count)
        return REX_TRUE;
    if (connection->transient_controls < YAMUX_TRANSIENT_CONTROLS)
        return REX_FALSE;
    return header->type == (rex_u8)REX_YAMUX_PING
           || connection->stream_used >= connection->stream_capacity;
}

static rex_result ensure_payload(rex_yamux *connection, rex_error *err)
{
    rex_u8 *payload;

    if (connection->input.decoded.length == 0U)
        return REX_OK;
#if defined(REX_YAMUX_TEST)
    if (yamux_test_fail_data) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux payload allocation failed");
        return REX_ERR_AGAIN;
    }
#endif
    payload = (rex_u8 *)malloc((rex_size)connection->input.decoded.length);
    if (payload == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux payload allocation failed");
        return REX_ERR_NOMEM;
    }
    connection->input.payload = payload;
    connection->input.payload_len = (rex_size)connection->input.decoded.length;
    connection->input.payload_read = 0U;
    return REX_OK;
}

static rex_result process_ready_frame(rex_yamux *connection, rex_error *err)
{
    rex_yamux_header *header = &connection->input.decoded;
    rex_u8 *payload = NULL;
    rex_size payload_len = 0U;
    rex_bool ready = connection->input.payload_ready;

    if (!connection->input.header_ready && !connection->input.payload_ready)
        return REX_OK;
    if (control_output_blocked(connection, header)) {
        connection->input_blocked = REX_TRUE;
        return REX_ERR_AGAIN;
    }
    if (!ensure_events(connection, YAMUX_MAX_FRAME_EVENTS + 1U, err)) {
        rex_result code =
            (err != NULL && err->code == REX_ERR_NOMEM) ? REX_ERR_NOMEM : REX_ERR_AGAIN;
        return code;
    }
    if (frame_needs_control(header) && !ensure_frames(connection, err)) {
        rex_result code =
            (err != NULL && err->code == REX_ERR_NOMEM) ? REX_ERR_NOMEM : REX_ERR_AGAIN;
        return code;
    }
    if (ready) {
        payload = connection->input.payload;
        payload_len = connection->input.payload_len;
    }
    if (!handle_frame(connection, header, payload, payload_len, err)) {
        if (connection->failed)
            return REX_ERR_INVALID;
        connection_fail(connection, "yamux frame handling failed");
        return REX_ERR_INVALID;
    }
    if (ready && connection->input.payload != NULL) {
        /* Rejected or unknown stream: the frame produced no DATA event. */
        free(connection->input.payload);
    }
    connection->input.payload = NULL;
    connection->input.payload_len = 0U;
    connection->input.payload_read = 0U;
    connection->input.header_len = 0U;
    connection->input.header_ready = REX_FALSE;
    connection->input.payload_ready = REX_FALSE;
    connection->input_blocked = REX_FALSE;
    return REX_OK;
}

rex_result
rex_yamux_input_reserve(rex_yamux *connection, rex_u8 **data, rex_size *capacity, rex_error *err)
{
    rex_result result;

    if (data != NULL)
        *data = NULL;
    if (capacity != NULL)
        *capacity = 0U;
    if (connection == NULL || data == NULL || capacity == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux input reserve");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    if (connection->input_blocked) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux input is waiting for control output");
        return REX_ERR_AGAIN;
    }
    for (;;) {
        if (connection->input.header_ready || connection->input.payload_ready) {
            result = process_ready_frame(connection, err);
            if (result != REX_OK)
                return result;
            continue;
        }
        if (connection->input.header_len < REX_YAMUX_HEADER_LEN) {
            *data = connection->input.header + connection->input.header_len;
            *capacity = REX_YAMUX_HEADER_LEN - connection->input.header_len;
            return REX_OK;
        }
        if (connection->input.decoded.type == (rex_u8)REX_YAMUX_DATA
            && connection->input.decoded.length != 0U) {
            if (connection->input.payload == NULL) {
                result = ensure_payload(connection, err);
                if (result != REX_OK)
                    return result;
            }
            if (connection->input.payload_read < connection->input.payload_len) {
                *data = connection->input.payload + connection->input.payload_read;
                *capacity = connection->input.payload_len - connection->input.payload_read;
                return REX_OK;
            }
            connection->input.payload_ready = REX_TRUE;
            continue;
        }
        connection->input.header_ready = REX_TRUE;
    }
}

rex_result rex_yamux_input_commit(rex_yamux *connection, rex_size len, rex_error *err)
{
    rex_result processed;

    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "yamux connection is null");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    if (len == 0U)
        return REX_OK;
    if (connection->input.header_len < REX_YAMUX_HEADER_LEN) {
        rex_yamux_header_result decoded;

        if (len > REX_YAMUX_HEADER_LEN - connection->input.header_len) {
            rex_error_set(err, REX_ERR_INVALID, "yamux input commit exceeds header");
            return REX_ERR_INVALID;
        }
        connection->input.header_len += len;
        if (connection->input.header_len != REX_YAMUX_HEADER_LEN)
            return REX_OK;
        decoded = rex_yamux_decode_header(
            connection->input.header,
            REX_YAMUX_HEADER_LEN,
            connection->config.max_frame_data,
            &connection->input.decoded
        );
        if (decoded != REX_YAMUX_HEADER_OK) {
            connection_fail(connection, "invalid frame header");
            rex_error_set(err, REX_ERR_INVALID, connection->last_error);
            return REX_ERR_INVALID;
        }
        if (connection->input.decoded.type != (rex_u8)REX_YAMUX_DATA
            || connection->input.decoded.length == 0U)
            connection->input.header_ready = REX_TRUE;
    } else {
        if (connection->input.payload == NULL
            || len > connection->input.payload_len - connection->input.payload_read) {
            rex_error_set(err, REX_ERR_INVALID, "yamux input commit exceeds payload");
            return REX_ERR_INVALID;
        }
        connection->input.payload_read += len;
        if (connection->input.payload_read == connection->input.payload_len)
            connection->input.payload_ready = REX_TRUE;
    }
    /* Process a completed frame now when capacity allows; a deferred frame
       stays ready and is retried by reserve/next_event after drain. */
    if (connection->input.header_ready || connection->input.payload_ready) {
        processed = process_ready_frame(connection, err);
        if (processed != REX_OK && processed != REX_ERR_AGAIN)
            return processed;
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
    if (connection->stream_used >= connection->stream_capacity
        || connection->pending_head < connection->pending_count) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux stream capacity or output is pending");
        return REX_ERR_AGAIN;
    }
    if (connection->next_stream_id == 0U || connection->next_stream_id > 0xFFFFFFFDU) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux stream id exhausted");
        return REX_ERR_CLOSED;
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

static rex_result prepare_stream_write(
    rex_yamux *connection,
    rex_u32 stream_id,
    rex_size len,
    rex_yamux_stream_state **out,
    rex_error *err
)
{
    rex_yamux_stream_state *stream;
    rex_size required_frames;
    rex_size required_output;

    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux write");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    stream = find_stream(connection, stream_id);
    if (stream == NULL || stream->fin_queued) {
        rex_error_set(err, REX_ERR_INVALID, "unknown or closed yamux stream");
        return REX_ERR_INVALID;
    }
    *out = stream;
    if (len == 0U)
        return REX_OK;
    required_frames =
        len / connection->config.max_frame_data + (len % connection->config.max_frame_data != 0U);
    if (required_frames > (REX_SIZE_MAX - len) / REX_YAMUX_HEADER_LEN
        || len + required_frames * REX_YAMUX_HEADER_LEN > connection->config.max_output_bytes) {
        rex_error_set(err, REX_ERR_INVALID, "yamux write exceeds output capacity");
        return REX_ERR_INVALID;
    }
    if (len > (rex_size)stream->send_window) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux send window is full");
        return REX_ERR_AGAIN;
    }
    required_output = len + required_frames * REX_YAMUX_HEADER_LEN;
    /* Existing receive credits must leave before more DATA is admitted;
       otherwise a continuously busy producer can starve WindowUpdate. */
    if (connection->pending_head < connection->pending_count
        || !can_queue_bytes(connection, required_output)) {
        rex_error_set(err, REX_ERR_AGAIN, "yamux output limit reached");
        return REX_ERR_AGAIN;
    }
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
    rex_size offset;
    rex_result result;

    if (accepted != NULL)
        *accepted = 0U;
    if (data == NULL && len != 0U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux write");
        return REX_ERR_INVALID;
    }
    result = prepare_stream_write(connection, stream_id, len, &stream, err);
    if (result != REX_OK)
        return result;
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

rex_result rex_yamux_write_stream_owned(
    rex_yamux *connection,
    rex_u32 stream_id,
    rex_buf *buffer,
    rex_error *err
)
{
    rex_yamux_stream_state *stream;
    rex_yamux_queued_frame *frame;
    rex_yamux_header header;
    rex_result result;

    if (buffer == NULL || (buffer->len != 0U && (buffer->data == NULL || buffer->base == NULL))) {
        rex_error_set(err, REX_ERR_INVALID, "invalid owned yamux buffer");
        return REX_ERR_INVALID;
    }
    result = prepare_stream_write(connection, stream_id, buffer->len, &stream, err);
    if (result != REX_OK)
        return result;
    if (buffer->len == 0U) {
        rex_buf_free(buffer);
        return REX_OK;
    }
    if (buffer->len > connection->config.max_frame_data) {
        result =
            rex_yamux_write_stream(connection, stream_id, buffer->data, buffer->len, NULL, err);
        if (result == REX_OK)
            rex_buf_free(buffer);
        return result;
    }
    if (!ensure_frames(connection, err))
        return REX_ERR_NOMEM;
    frame = &connection->frames[connection->frame_count];
    memset(frame, 0, sizeof(*frame));
    header.version = REX_YAMUX_VERSION;
    header.type = (rex_u8)REX_YAMUX_DATA;
    header.flags = 0U;
    header.stream_id = stream_id;
    header.length = (rex_u32)buffer->len;
    rex_yamux_encode_header(frame->header, &header);
    frame->body = buffer->data;
    frame->body_len = buffer->len;
    frame->allocation = buffer->base;
    if ((rex_size)(frame->body - frame->allocation) >= REX_YAMUX_HEADER_LEN)
        memcpy(frame->body - REX_YAMUX_HEADER_LEN, frame->header, REX_YAMUX_HEADER_LEN);
    ++connection->frame_count;
    connection->queued_output_bytes += (rex_size)REX_YAMUX_HEADER_LEN + buffer->len;
    stream->send_window -= (rex_u32)buffer->len;
    rex_buf_init(buffer);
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
    if (stream == NULL || stream->fin_queued) {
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
    stream->fin_queued = 1U;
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

rex_result
rex_yamux_consume_stream(rex_yamux *connection, rex_u32 stream_id, rex_size len, rex_error *err)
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
        rex_result result;

        if (stream->recv_window > 0xFFFFFFFFU - delta) {
            connection_fail(connection, "receive window overflow");
            rex_error_set(err, REX_ERR_INVALID, "receive window overflow");
            return REX_ERR_INVALID;
        }
        result = queue_frame(
            connection,
            (rex_u8)REX_YAMUX_WINDOW_UPDATE,
            0U,
            stream_id,
            delta,
            NULL,
            err
        );
        if (result == REX_OK) {
            stream->pending_update = 0U;
            stream->recv_window += delta;
        }
        return result;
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
    if (connection == NULL || event == NULL)
        return 0;
    if (connection->event_head == connection->event_count
        && (connection->input.header_ready || connection->input.payload_ready))
        process_ready_frame(connection, NULL);
    if (connection->event_head == connection->event_count) {
        if (connection->failed && !connection->terminal_event_emitted) {
            memset(event, 0, sizeof(*event));
            event->type = REX_YAMUX_EV_ERROR;
            connection->terminal_event_emitted = REX_TRUE;
            return 1;
        }
        return 0;
    }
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

static void resume_output_input(rex_yamux *connection)
{
    if (!connection->input_blocked)
        return;
    connection->input_blocked = REX_FALSE;
    if (connection->input.header_ready || connection->input.payload_ready)
        process_ready_frame(connection, NULL);
}

static void release_head_frame(rex_yamux *connection, rex_yamux_frame *out)
{
    rex_yamux_queued_frame *frame = &connection->frames[connection->frame_head];

    if (out != NULL) {
        memcpy(out->header, frame->header, REX_YAMUX_HEADER_LEN);
        out->body = frame->body;
        out->body_len = frame->body_len;
        out->allocation = frame->allocation;
    } else {
        free(frame->allocation);
    }
    connection->queued_output_bytes -= (rex_size)REX_YAMUX_HEADER_LEN + frame->body_len;
    if (frame->body_len == 0U) {
        if (frame->owner_slot != 0U) {
            rex_yamux_stream_state *owner = &connection->streams[frame->owner_slot - 1U];
            --owner->queued_controls;
            if (owner->slot_state == YAMUX_SLOT_DRAINING && owner->queued_controls == 0U) {
                owner->slot_state = YAMUX_SLOT_FREE;
                --connection->stream_used;
            }
        } else {
            --connection->transient_controls;
        }
    }
    frame->body = NULL;
    frame->body_len = 0U;
    frame->allocation = NULL;
    connection->frame_offset = 0U;
    ++connection->frame_head;
    if (connection->frame_head == connection->frame_count) {
        connection->frame_head = 0U;
        connection->frame_count = 0U;
    }
}

static rex_result freeze_pending_updates(rex_yamux *connection, rex_error *err)
{
    while (connection->pending_head < connection->pending_count) {
        rex_yamux_pending_update *pending = &connection->pending[connection->pending_head];
        rex_yamux_stream_state *owner = find_control_owner(connection, pending->id);
        rex_yamux_queued_frame *frame;
        rex_yamux_header header;

        /* One frozen credit per stream is enough. Later credit stays in its
           coalescing pending entry until the existing control leaves. */
        if (owner == NULL) {
            rex_error_set(err, REX_ERR_INTERNAL, "yamux pending credit has no stream owner");
            return REX_ERR_INTERNAL;
        }
        if (owner->queued_controls != 0U)
            break;
        if (!ensure_frames(connection, err))
            return REX_ERR_NOMEM;
        frame = &connection->frames[connection->frame_count];
        memset(frame, 0, sizeof(*frame));
        header.version = REX_YAMUX_VERSION;
        header.type = (rex_u8)REX_YAMUX_WINDOW_UPDATE;
        header.flags = 0U;
        header.stream_id = pending->id;
        header.length = pending->delta;
        rex_yamux_encode_header(frame->header, &header);
        frame->owner_slot = (rex_u32)(owner - connection->streams) + 1U;
        ++owner->queued_controls;
        ++connection->frame_count;
        connection->queued_output_bytes += REX_YAMUX_HEADER_LEN;
        ++connection->pending_head;
    }
    if (connection->pending_head == connection->pending_count) {
        connection->pending_head = 0U;
        connection->pending_count = 0U;
    }
    return REX_OK;
}

rex_result
rex_yamux_peek_output(rex_yamux *connection, const rex_u8 **data, rex_size *len, rex_error *err)
{
    const rex_yamux_queued_frame *frame;
    rex_size offset;
    rex_result result;

    if (data != NULL)
        *data = NULL;
    if (len != NULL)
        *len = 0U;
    if (connection == NULL || data == NULL || len == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux output peek");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    result = freeze_pending_updates(connection, err);
    if (result != REX_OK)
        return result;
    resume_output_input(connection);
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, connection->last_error);
        return REX_ERR_CLOSED;
    }
    if (connection->frame_head == connection->frame_count)
        return REX_OK;
    frame = &connection->frames[connection->frame_head];
    offset = connection->frame_offset;
    if (frame->allocation != NULL
        && (rex_size)(frame->body - frame->allocation) >= REX_YAMUX_HEADER_LEN) {
        *data = frame->body - REX_YAMUX_HEADER_LEN + offset;
        *len = (rex_size)REX_YAMUX_HEADER_LEN + frame->body_len - offset;
    } else if (offset < REX_YAMUX_HEADER_LEN) {
        *data = frame->header + offset;
        *len = REX_YAMUX_HEADER_LEN - offset;
    } else {
        offset -= REX_YAMUX_HEADER_LEN;
        *data = frame->body + offset;
        *len = frame->body_len - offset;
    }
    return REX_OK;
}

rex_result rex_yamux_copy_output(
    rex_yamux *connection,
    rex_u8 *out,
    rex_size capacity,
    rex_size *copied,
    rex_error *err
)
{
    rex_size index;
    rex_size offset;
    rex_size total = 0U;
    rex_result result;

    if (copied != NULL)
        *copied = 0U;
    if (connection == NULL || copied == NULL || (out == NULL && capacity != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux output copy");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    if (capacity == 0U)
        return REX_OK;
    /* A copied credit must become an immutable queued header: neither later
       consumption nor stream removal may change a staged wire prefix. */
    result = freeze_pending_updates(connection, err);
    if (result != REX_OK)
        return result;
    resume_output_input(connection);
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, connection->last_error);
        return REX_ERR_CLOSED;
    }
    offset = connection->frame_offset;
    for (index = connection->frame_head; index < connection->frame_count && total < capacity;
         ++index) {
        const rex_yamux_queued_frame *frame = &connection->frames[index];
        rex_size count;

        if (offset < REX_YAMUX_HEADER_LEN) {
            count = REX_YAMUX_HEADER_LEN - offset;
            if (count > capacity - total)
                count = capacity - total;
            memcpy(out + total, frame->header + offset, count);
            total += count;
            offset += count;
        }
        if (offset >= REX_YAMUX_HEADER_LEN && total < capacity) {
            rex_size body_offset = offset - REX_YAMUX_HEADER_LEN;

            count = frame->body_len - body_offset;
            if (count > capacity - total)
                count = capacity - total;
            if (count != 0U)
                memcpy(out + total, frame->body + body_offset, count);
            total += count;
        }
        offset = 0U;
    }
    *copied = total;
    return REX_OK;
}

rex_result rex_yamux_consume_output(rex_yamux *connection, rex_size len, rex_error *err)
{
    if (connection == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux output consumption");
        return REX_ERR_INVALID;
    }
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection failed");
        return REX_ERR_CLOSED;
    }
    if (len > connection->queued_output_bytes - connection->frame_offset) {
        rex_error_set(err, REX_ERR_INVALID, "yamux output consumption exceeds queued bytes");
        return REX_ERR_INVALID;
    }
    while (len != 0U) {
        const rex_yamux_queued_frame *frame = &connection->frames[connection->frame_head];
        rex_size remaining =
            (rex_size)REX_YAMUX_HEADER_LEN + frame->body_len - connection->frame_offset;

        if (len < remaining) {
            connection->frame_offset += len;
            break;
        }
        len -= remaining;
        release_head_frame(connection, NULL);
    }
    resume_output_input(connection);
    if (connection->failed) {
        rex_error_set(err, REX_ERR_CLOSED, connection->last_error);
        return REX_ERR_CLOSED;
    }
    return REX_OK;
}

int rex_yamux_next_frame(rex_yamux *connection, rex_yamux_frame *frame)
{
    rex_yamux_header header;
    rex_yamux_pending_update pending;

    if (connection == NULL || frame == NULL || connection->frame_offset != 0U)
        return 0;
    resume_output_input(connection);
    if (connection->frame_head < connection->frame_count) {
        release_head_frame(connection, frame);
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
    free(frame->allocation);
    frame->body = NULL;
    frame->body_len = 0U;
    frame->allocation = NULL;
}

rex_result rex_yamux_take_output(rex_yamux *connection, rex_buf *out, rex_error *err)
{
    rex_yamux_frame frame;
    rex_result result;

    if (connection == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid yamux output request");
        return REX_ERR_INVALID;
    }
    if (connection->frame_offset != 0U) {
        rex_error_set(err, REX_ERR_INVALID, "yamux output frame is partially consumed");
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

rex_bool rex_yamux_input_blocked(const rex_yamux *connection)
{
    return connection != NULL && connection->input_blocked;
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

rex_u32 rex_yamux_stream_write_capacity(const rex_yamux *connection, rex_u32 stream_id)
{
    const rex_yamux_stream_state *stream = find_stream_const(connection, stream_id);
    rex_size queued;
    rex_size available;

    if (stream == NULL || stream->fin_queued || connection->failed
        || connection->pending_head < connection->pending_count)
        return 0U;
    queued = queue_output_bytes(connection);
    if (queued >= connection->config.max_output_bytes
        || connection->config.max_output_bytes - queued <= REX_YAMUX_HEADER_LEN)
        return 0U;
    available = connection->config.max_output_bytes - queued - REX_YAMUX_HEADER_LEN;
    if (available > connection->config.max_frame_data)
        available = connection->config.max_frame_data;
    if (available > stream->send_window)
        available = stream->send_window;
    return (rex_u32)available;
}

void rex_yamux_discard_output(rex_yamux *connection)
{
    rex_size index;

    if (connection == NULL)
        return;
    for (index = connection->frame_head; index < connection->frame_count; ++index)
        free(connection->frames[index].allocation);
    connection->frame_head = 0U;
    connection->frame_count = 0U;
    connection->frame_offset = 0U;
    connection->pending_head = 0U;
    connection->pending_count = 0U;
    connection->queued_output_bytes = 0U;
    connection->transient_controls = 0U;
    for (index = 0U; index < connection->stream_capacity; ++index) {
        rex_yamux_stream_state *stream = &connection->streams[index];

        stream->queued_controls = 0U;
        if (stream->slot_state == YAMUX_SLOT_DRAINING) {
            stream->slot_state = YAMUX_SLOT_FREE;
            --connection->stream_used;
        }
    }
}

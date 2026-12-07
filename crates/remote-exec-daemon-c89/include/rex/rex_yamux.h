#ifndef REX_YAMUX_H
#define REX_YAMUX_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_buf.h"

/* Single-threaded: all yamux state and functions must be used from one owner
   thread (the daemon event-loop owner). No internal locking is provided. */

#define REX_YAMUX_HEADER_LEN 12U
#define REX_YAMUX_VERSION 0U
#define REX_YAMUX_INITIAL_WINDOW (256U * 1024U)
#define REX_YAMUX_MAX_FRAME_DATA (16U * 1024U)
#define REX_YAMUX_DEFAULT_MAX_OUTPUT (8U * 1024U * 1024U)
#define REX_YAMUX_DEFAULT_MAX_STREAMS 512U

typedef enum {
    REX_YAMUX_MODE_CLIENT = 0,
    REX_YAMUX_MODE_SERVER = 1
} rex_yamux_mode;

typedef enum {
    REX_YAMUX_DATA = 0,
    REX_YAMUX_WINDOW_UPDATE = 1,
    REX_YAMUX_PING = 2,
    REX_YAMUX_GO_AWAY = 3
} rex_yamux_frame_type;

typedef enum {
    REX_YAMUX_FLAG_SYN = 0x1,
    REX_YAMUX_FLAG_ACK = 0x2,
    REX_YAMUX_FLAG_FIN = 0x4,
    REX_YAMUX_FLAG_RST = 0x8
} rex_yamux_flag;

typedef enum {
    REX_YAMUX_HEADER_OK = 0,
    REX_YAMUX_HEADER_TRUNCATED,
    REX_YAMUX_HEADER_BAD_VERSION,
    REX_YAMUX_HEADER_BAD_TYPE,
    REX_YAMUX_HEADER_DATA_TOO_LARGE
} rex_yamux_header_result;

typedef struct {
    rex_u8 version;
    rex_u8 type;
    rex_u16 flags;
    rex_u32 stream_id;
    rex_u32 length;
} rex_yamux_header;

typedef enum {
    REX_YAMUX_EV_STREAM_OPENED = 0,
    REX_YAMUX_EV_STREAM_DATA,
    REX_YAMUX_EV_STREAM_CLOSED,
    REX_YAMUX_EV_STREAM_RESET,
    REX_YAMUX_EV_STREAM_WRITABLE,
    REX_YAMUX_EV_PING,
    REX_YAMUX_EV_PING_ACK,
    REX_YAMUX_EV_CONNECTION_CLOSED,
    REX_YAMUX_EV_ERROR
} rex_yamux_event_type;

typedef struct {
    rex_yamux_event_type type;
    rex_u32 stream_id;
    rex_u8 *data;
    rex_size len;
    rex_u32 ping_value;
} rex_yamux_event;

typedef struct {
    rex_u8 header[REX_YAMUX_HEADER_LEN];
    rex_u8 *body;
    rex_size body_len;
    /* Allocation owner; body may point past reserved prefix bytes. Only
       rex_yamux_frame_release releases this storage. */
    rex_u8 *allocation;
} rex_yamux_frame;

typedef struct {
    rex_u32 initial_window;
    rex_u32 max_frame_data;
    rex_u32 max_streams;
    rex_size max_output_bytes;
} rex_yamux_config;

typedef struct rex_yamux rex_yamux;

void rex_yamux_default_config(rex_yamux_config *config);
rex_yamux *rex_yamux_create(rex_yamux_mode mode, const rex_yamux_config *config, rex_error *err);
void rex_yamux_destroy(rex_yamux *connection);

rex_yamux_header_result rex_yamux_decode_header(
    const rex_u8 *data,
    rex_size len,
    rex_u32 max_frame_data,
    rex_yamux_header *out
);
void rex_yamux_encode_header(rex_u8 out[REX_YAMUX_HEADER_LEN], const rex_yamux_header *header);

/* Streaming input: reserve the next writable region, read socket bytes
   directly into it, then commit exactly the bytes read. AGAIN means the
   parser needs event/output progress before accepting more input; the
   caller must not read more until a later reserve succeeds. */
rex_result
rex_yamux_input_reserve(rex_yamux *connection, rex_u8 **data, rex_size *capacity, rex_error *err);
rex_result rex_yamux_input_commit(rex_yamux *connection, rex_size len, rex_error *err);
/* True while a completed frame is waiting for bounded control output. Drain
   output; do not read more network bytes. */
rex_bool rex_yamux_input_blocked(const rex_yamux *connection);
rex_result rex_yamux_open_stream(rex_yamux *connection, rex_u32 *stream_id, rex_error *err);
/* AGAIN accepts no bytes. Retry after window/output progress; a write that
   cannot ever fit max_output_bytes is INVALID rather than retryable. */
rex_result rex_yamux_write_stream(
    rex_yamux *connection,
    rex_u32 stream_id,
    const rex_u8 *data,
    rex_size len,
    rex_size *accepted,
    rex_error *err
);
/* OK consumes buffer and resets it to empty; every failure retains it.
   A single-frame buffer transfers its allocation without copying. Larger
   writes use the copying stream API and free buffer only after acceptance.
   Reserve HEADER_LEN prefix bytes to make header/payload output contiguous. */
rex_result rex_yamux_write_stream_owned(
    rex_yamux *connection,
    rex_u32 stream_id,
    rex_buf *buffer,
    rex_error *err
);
/* OK accepts ownership of FIN/RST, including under DATA backpressure. Headers
   use bounded storage separate from the DATA byte limit and preserve order. */
rex_result rex_yamux_finish_stream(rex_yamux *connection, rex_u32 stream_id, rex_error *err);
rex_result rex_yamux_reset_stream(rex_yamux *connection, rex_u32 stream_id, rex_error *err);
rex_result
rex_yamux_consume_stream(rex_yamux *connection, rex_u32 stream_id, rex_size len, rex_error *err);
rex_result rex_yamux_ping(rex_yamux *connection, rex_u32 value, rex_error *err);

/* On success, event->data is a system-allocated chunk owned by the event;
   release it with rex_yamux_event_release(). */
int rex_yamux_next_event(rex_yamux *connection, rex_yamux_event *event);
void rex_yamux_event_release(rex_yamux_event *event);
/* Borrows the next contiguous wire span until the next mux mutation. The
   caller may send synchronously, then consume exactly the accepted bytes.
   Empty output returns OK with NULL data and zero length. Queue charge is
   retained until consumption completes the entire frame. */
rex_result
rex_yamux_peek_output(rex_yamux *connection, const rex_u8 **data, rex_size *len, rex_error *err);
/* Copy a wire prefix without releasing queue storage or control ownership.
   Repeating a copy before consumption returns the same prefix. Empty output
   returns OK with zero copied bytes. Consume only bytes accepted by the
   transport; a partial frame retains its entire queue charge. */
rex_result rex_yamux_copy_output(
    rex_yamux *connection,
    rex_u8 *out,
    rex_size capacity,
    rex_size *copied,
    rex_error *err
);
rex_result rex_yamux_consume_output(rex_yamux *connection, rex_size len, rex_error *err);
/* Whole-frame consumers may instead take ownership of frame->allocation and
   release it with rex_yamux_frame_release(). Do not mix these APIs with
   partially consumed byte output: next_frame returns zero in that case. */
int rex_yamux_next_frame(rex_yamux *connection, rex_yamux_frame *frame);
void rex_yamux_frame_release(rex_yamux_frame *frame);
rex_result rex_yamux_take_output(rex_yamux *connection, rex_buf *out, rex_error *err);

rex_bool rex_yamux_closed(const rex_yamux *connection);
rex_bool rex_yamux_failed(const rex_yamux *connection);
const char *rex_yamux_last_error(const rex_yamux *connection);

#if defined(REX_YAMUX_TEST)
void rex_yamux_test_fail_create(int enabled);
void rex_yamux_test_fail_events(int enabled);
void rex_yamux_test_fail_data(int enabled);
void rex_yamux_test_fail_frames(int enabled);
void rex_yamux_test_fail_pending(int enabled);
rex_size rex_yamux_test_event_count(const rex_yamux *connection);
/* Seed otherwise unreachable receive-accounting states for defensive checks. */
rex_result rex_yamux_test_set_receive_state(
    rex_yamux *connection,
    rex_u32 stream_id,
    rex_u32 window,
    rex_u32 pending_update,
    rex_u32 unconsumed
);
rex_result
rex_yamux_test_set_pending_delta(rex_yamux *connection, rex_u32 stream_id, rex_u32 delta);
#endif
rex_bool rex_yamux_has_stream(const rex_yamux *connection, rex_u32 stream_id);
rex_u32 rex_yamux_stream_count(const rex_yamux *connection);
rex_u32 rex_yamux_send_window(const rex_yamux *connection, rex_u32 stream_id);
rex_u32 rex_yamux_recv_window(const rex_yamux *connection, rex_u32 stream_id);
/* Derived DATA admission limit for one frame, including stream/global
   capacity and pending receive-credit priority. Zero means wait for output
   or peer credit progress before preparing another payload. */
rex_u32 rex_yamux_stream_write_capacity(const rex_yamux *connection, rex_u32 stream_id);
rex_size rex_yamux_output_bytes(const rex_yamux *connection);
void rex_yamux_discard_output(rex_yamux *connection);

#endif
